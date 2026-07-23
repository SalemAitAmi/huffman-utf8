#include "huffman.h"
#include <math.h>
/* ── LE writers ───────────────────────────────────────────────────────── */
static int wr8 (FILE *f, uint8_t  v){ return fputc(v, f) == EOF ? -1 : 0; }
static int wr16(FILE *f, uint16_t v){ uint8_t b[2]={(uint8_t)v,(uint8_t)(v>>8)}; return fwrite(b,1,2,f)==2?0:-1; }
static int wr32(FILE *f, uint32_t v){ uint8_t b[4]; for(int i=0;i<4;i++) b[i]=(uint8_t)(v>>(i*8)); return fwrite(b,1,4,f)==4?0:-1; }
static int wr64(FILE *f, uint64_t v){ uint8_t b[8]; for(int i=0;i<8;i++) b[i]=(uint8_t)(v>>(i*8)); return fwrite(b,1,8,f)==8?0:-1; }
static int wrv (FILE *f, uint32_t v){ while (v>=0x80u){ if (wr8(f,(uint8_t)((v&0x7Fu)|0x80u))) return -1; v>>=7; } return wr8(f,(uint8_t)v); }
static int vlen(uint32_t v){ int n=1; while (v>=0x80u){ v>>=7; n++; } return n; }
const char *huff_strategy_name(int s)
{
    static const char *N[] = { "flat", "ext", "canon" };
    return (s >= 0 && s <= 2) ? N[s] : "?";
}
/* ── Static symbol table (dense remap) ────────────────────────────────── */
#define ST_EMPTY 0xFFFFFFFFu
static uint64_t a_cnt[128];  static uint16_t a_ix[128];   /* ASCII fast lane */
static uint32_t h_key[HUFF_HASH_SIZE];
static uint64_t h_cnt[HUFF_HASH_SIZE];
static uint16_t h_ix [HUFF_HASH_SIZE];
static uint32_t st_cp[HUFF_MAX_SYMBOLS];
static uint64_t st_fr[HUFF_MAX_SYMBOLS];
static uint64_t b_cnt[256];  static uint16_t b_ix[256];
static uint8_t  g_len[HUFF_MAX_SYMBOLS];
static huff_code_t g_codes[HUFF_MAX_SYMBOLS];
/*  st_distinct is ONLY the distinct-code-point counter used for overflow
 *  detection.  It is *not* the length of st_cp[]/st_fr[] — conflating the
 *  two is what let a never-materialised table through to the encoder.   */
static int st_distinct, st_of;
/*  Avalanche mix (lowbias32) then mask.  The previous hsh() used
 *  `>> (32 - 13)`, hardcoding a 13-bit result: at SYMS=16384 the table has
 *  32768 slots and half of them were unreachable, silently doubling the
 *  load factor.  Mixing first makes masking the low bits correct at any
 *  power-of-two size.                                                   */
static inline uint32_t mix32(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
static inline size_t hsh(uint32_t cp)
{ return (size_t)(mix32(cp) & (HUFF_HASH_SIZE - 1)); }
static void st_reset(void)
{
    memset(a_cnt, 0, sizeof a_cnt);
    memset(a_ix,  0, sizeof a_ix);
    memset(h_cnt, 0, sizeof h_cnt);
    memset(h_ix,  0, sizeof h_ix);
    memset(b_cnt, 0, sizeof b_cnt);
    memset(st_cp, 0, sizeof st_cp);
    memset(st_fr, 0, sizeof st_fr);
    for (int i = 0; i < HUFF_HASH_SIZE; i++) h_key[i] = ST_EMPTY;
    st_distinct = 0; st_of = 0;
}
static inline void st_bump(uint32_t cp)
{
    if (cp < 128u) { if (!a_cnt[cp]++) { if (++st_distinct > HUFF_MAX_SYMBOLS) st_of = 1; } return; }
    size_t s = hsh(cp);
    for (;;) {
        if (h_key[s] == cp)       { h_cnt[s]++; return; }
        if (h_key[s] == ST_EMPTY) {
            if (++st_distinct > HUFF_MAX_SYMBOLS) { st_of = 1; st_distinct = HUFF_MAX_SYMBOLS; return; }
            h_key[s] = cp; h_cnt[s] = 1; return;
        }
        s = (s + 1) & (HUFF_HASH_SIZE - 1);
    }
}
static inline int st_find(uint32_t cp)
{
    if (cp < 128u) return a_ix[cp];
    size_t s = hsh(cp);
    while (h_key[s] != cp) s = (s + 1) & (HUFF_HASH_SIZE - 1);
    return h_ix[s];
}
/* heapsort (cp, fr) pairs by cp — no qsort, no hidden malloc */
static void st_sort(int n)
{
    #define LT(i,j) (st_cp[i] < st_cp[j])
    #define SWP(i,j) do{ uint32_t c=st_cp[i]; st_cp[i]=st_cp[j]; st_cp[j]=c; \
                         uint64_t f=st_fr[i]; st_fr[i]=st_fr[j]; st_fr[j]=f; }while(0)
    for (int s = n/2 - 1; s >= 0; s--) {
        int i = s;
        for (;;) { int l=2*i+1,r=l+1,m=i;
            if (l<n && LT(m,l)) m=l;
            if (r<n && LT(m,r)) m=r;
            if (m==i) break; SWP(m,i); i=m; }
    }
    for (int e = n-1; e > 0; e--) {
        SWP(0,e);
        int i = 0;
        for (;;) { int l=2*i+1,r=l+1,m=i;
            if (l<e && LT(m,l)) m=l;
            if (r<e && LT(m,r)) m=r;
            if (m==i) break; SWP(m,i); i=m; }
    }
    #undef LT
    #undef SWP
}
/*  Materialise the dense code-point alphabet: collect -> sort by code
 *  point (so the header can delta-varint it) -> return the length.
 *  Unconditional whenever we scanned for code points.  Returns -1 on
 *  overflow.                                                           */
static int st_materialise(void)
{
    if (st_of) return -1;
    int k = 0;
    for (uint32_t c = 0; c < 128; c++)
        if (a_cnt[c]) { if (k >= HUFF_MAX_SYMBOLS) return -1; st_cp[k]=c; st_fr[k]=a_cnt[c]; k++; }
    for (int s = 0; s < HUFF_HASH_SIZE; s++)
        if (h_key[s] != ST_EMPTY) { if (k >= HUFF_MAX_SYMBOLS) return -1;
                                    st_cp[k]=h_key[s]; st_fr[k]=h_cnt[s]; k++; }
    st_sort(k);
    return k;
}
static double entropy(const uint64_t *f, int n, uint64_t N)
{
    if (!N) return 0.0;
    double h = 0.0;
    for (int i = 0; i < n; i++) if (f[i]) {
        double p = (double)f[i] / (double)N;
        h -= p * log2(p);
    }
    return h;
}
static uint64_t hdr_est(const uint32_t *cp, int n)
{
    uint64_t b = HUFF_HDR_FIXED; uint32_t prev = 0;
    for (int i = 0; i < n; i++) { b += (uint64_t)vlen(cp[i] - prev) + 1; prev = cp[i]; }
    return b;
}
/* ── Strategy selection (we have exact frequencies — use them) ────────── */
static void pick_strategy(const uint64_t *fr, const uint8_t *len, int n,
                          uint64_t N, int *hw_out, int *strat_out, double *pext_out)
{
    int maxlen = huff_max_code_len(len, n);
    if (n <= 1) { *hw_out = 1; *strat_out = HUFF_S_FLAT; *pext_out = 0; return; }
    if (maxlen <= HUFF_FLAT_MAX) { *hw_out = maxlen; *strat_out = HUFF_S_FLAT; *pext_out = 0.0; return; }
    const double c_fill = 4.0, c_ext = 3.0, c_canon = 8.0;
    int best_hw = 8; double best = 1e300, best_p = 1.0;
    int hi = maxlen - 1; if (hi > HUFF_MAX_HWIDTH) hi = HUFF_MAX_HWIDTH;
    for (int hw = 6; hw <= hi; hw++) {
        uint64_t long_f = 0;
        for (int i = 0; i < n; i++) if (len[i] > hw) long_f += fr[i];
        double p = N ? (double)long_f / (double)N : 0.0;
        double cost = c_fill * (double)(1u << hw) + (double)N * (1.0 + c_ext * p);
        if (cost < best) { best = cost; best_hw = hw; best_p = p; }
    }
    if ((double)N * c_canon < best) { *hw_out = 1; *strat_out = HUFF_S_CANON; *pext_out = 1.0; return; }
    *hw_out = best_hw; *strat_out = HUFF_S_EXT; *pext_out = best_p;
}
/* ═══ Encode ══════════════════════════════════════════════════════════ */
int huff_encode(const char *in, const char *out, const huff_cfg_t *cfg)
{
    FILE *fin = fopen(in, "rb");
    if (!fin) { fprintf(stderr, "encode: cannot open %s\n", in); return HUFF_ERR_IO; }
    size_t winsz = cfg->winsz ? cfg->winsz : HUFF_DEFAULT_WINSZ;
    uint8_t *iobuf = (uint8_t *)malloc(winsz + 8);
    if (!iobuf) { fclose(fin); return HUFF_ERR_MEM; }
    const int want_utf8 = (cfg->alphabet != HUFF_ALPHA_BYTE);
    /* ── Pass 1: count bytes and (optionally) code points ───────────── */
    st_reset();
    uint64_t file_size = 0, n_cp = 0, n_escape = 0, n_multi = 0;
    size_t carry = 0;
    for (;;) {
        size_t got = fread(iobuf + carry, 1, winsz - carry, fin);
        if (got == 0 && carry == 0) break;
        size_t avail = carry + got;
        file_size += got;
        for (size_t i = carry; i < avail; i++) b_cnt[iobuf[i]]++;
        if (!want_utf8) { carry = 0; if (got == 0) break; continue; }
        size_t i = 0;
        while (i < avail) {
            uint32_t cp; int k = huff_utf8_decode(iobuf + i, avail - i, &cp);
            if (k == 0 && got != 0) break;                  /* truncated: carry */
            if (k <= 0) { cp = HUFF_CP_ESCAPE + iobuf[i]; k = 1; n_escape++; }
            else if (k > 1) n_multi++;
            st_bump(cp); n_cp++; i += (size_t)k;
        }
        carry = avail - i;
        if (carry) memmove(iobuf, iobuf + i, carry);
        if (got == 0) { carry = 0; break; }
    }
    /* ── Edge case: empty file ───────────────────────────────────────── */
    if (file_size == 0) {
        free(iobuf); fclose(fin);
        FILE *fo = fopen(out, "wb");
        if (!fo) return HUFF_ERR_IO;
        wr32(fo, HUFF_MAGIC); wr8(fo, HUFF_VERSION); wr8(fo, 0);
        wr8(fo, HUFF_S_FLAT); wr8(fo, 1); wr8(fo, 0); wr8(fo, 0);
        wr16(fo, 0); wr64(fo, 0); wr64(fo, 0); wr64(fo, 0);
        fclose(fo);
        if (cfg->verbose) fprintf(stderr, "alphabet   : none (empty input)\n");
        return HUFF_OK;
    }
    /* ── Materialise the code-point alphabet (ALWAYS, if we scanned) ──
     *  BUGFIX: this used to live inside the `auto` estimator behind an
     *  `n_multi > 0` guard, so `--alphabet utf8` on input without any
     *  valid multi-byte sequence ran with an all-zero table.           */
    int utf8_n = want_utf8 ? st_materialise() : -1;
    int utf8_ok = (utf8_n > 0);
    /* ── Estimate both alphabets ─────────────────────────────────────── */
    double est_b, est_u = -1.0;
    {
        uint32_t bcp[256]; uint64_t bfr[256]; int k = 0;
        for (int i = 0; i < 256; i++) if (b_cnt[i]) { bcp[k]=(uint32_t)i; bfr[k]=b_cnt[i]; k++; }
        est_b = (double)hdr_est(bcp, k) + (double)file_size * entropy(bfr, k, file_size) / 8.0;
    }
    if (utf8_ok)
        est_u = (double)hdr_est(st_cp, utf8_n) +
                (double)n_cp * entropy(st_fr, utf8_n, n_cp) / 8.0;
    /* ── Decide ──────────────────────────────────────────────────────── */
    int use_utf8;
    if (cfg->alphabet == HUFF_ALPHA_BYTE) {
        use_utf8 = 0;
    } else if (cfg->alphabet == HUFF_ALPHA_UTF8) {
        if (!utf8_ok) {
            free(iobuf); fclose(fin);
            fprintf(stderr, "encode: alphabet overflow (>%d code points); "
                            "rebuild with -DHUFF_MAX_SYMBOLS=N\n", HUFF_MAX_SYMBOLS);
            return HUFF_ERR_ALPHA;
        }
        use_utf8 = 1;
    } else {  /* auto: pure-ASCII input encodes identically in byte mode and
               * skips the UTF-8 decode at both ends, so require multibyte. */
        use_utf8 = utf8_ok && n_multi > 0 && est_u < est_b;
        if (cfg->verbose && want_utf8 && st_of)
            fprintf(stderr,
                "alphabet   : byte  (FALLBACK: the utf8 alphabet overflowed at "
                ">%d distinct code points — rebuild with SYMS=16384 to keep the\n"
                "             code-point alphabet for this input)\n",
                HUFF_MAX_SYMBOLS);
    }
    /* ── Build the dense alphabet + the pass-2 lookup maps ───────────── */
    int n; uint64_t n_syms;
    if (use_utf8) {
        n = utf8_n; n_syms = n_cp;
        for (int i = 0; i < n; i++) {
            uint32_t cp = st_cp[i];
            if (cp < 128u) a_ix[cp] = (uint16_t)i;
            else { size_t s = hsh(cp);
                   while (h_key[s] != cp) s = (s + 1) & (HUFF_HASH_SIZE - 1);
                   h_ix[s] = (uint16_t)i; }
        }
    } else {
        n = 0;
        for (int i = 0; i < 256; i++)
            if (b_cnt[i]) { st_cp[n]=(uint32_t)i; st_fr[n]=b_cnt[i]; b_ix[i]=(uint16_t)n; n++; }
        n_syms = file_size;
    }
    /* ── Invariant: the table must account for every symbol we emit ───
     *  Cheap (O(n)) tripwire for "table not built" / "table out of sync
     *  with the stream" — the exact bug class the diff matrix caught.  */
    {
        uint64_t tot = 0;
        for (int i = 0; i < n; i++) tot += st_fr[i];
        if (n == 0 || tot != n_syms) {
            fprintf(stderr, "encode: internal error: symbol table inconsistent "
                            "(n=%d, sum(freq)=%llu, symbols=%llu)\n",
                    n, (unsigned long long)tot, (unsigned long long)n_syms);
            free(iobuf); fclose(fin);
            return HUFF_ERR_FMT;
        }
    }
    /* ── Lengths, limiting, canonical codes ──────────────────────────── */
    int limit = cfg->limit > 0 ? cfg->limit : HUFF_MAX_CODE_LEN;
    int rc = huff_build_lengths(st_fr, n, g_len, limit);
    if (rc) { free(iobuf); fclose(fin); return rc; }
    huff_gen_canonical(g_len, n, g_codes);
    int maxlen = huff_max_code_len(g_len, n);
    uint64_t comp_bits = 0;
    for (int i = 0; i < n; i++) comp_bits += st_fr[i] * (uint64_t)g_len[i];
    /* ── Stored fallback: cap worst-case expansion at +36 bytes ───────
     *  Both terms are exact (hdr_est mirrors the writer, comp_bits is
     *  counted), so the decision is not a heuristic.                   */
    uint64_t hdr_sz  = hdr_est(st_cp, n);
    uint64_t payload = (comp_bits + 7) / 8;
    int stored = (hdr_sz + payload) >= (HUFF_HDR_FIXED + file_size);
    FILE *fout = fopen(out, "wb");
    if (!fout) { free(iobuf); fclose(fin); return HUFF_ERR_IO; }
    if (stored) {
        wr32(fout, HUFF_MAGIC);
        wr8 (fout, HUFF_VERSION);
        wr8 (fout, HUFF_F_STORED);
        wr8 (fout, HUFF_S_FLAT);
        wr8 (fout, 0);                      /* hw_hint */
        wr8 (fout, 0);                      /* maxlen  */
        wr8 (fout, 0);
        wr16(fout, 0);                      /* nsym    */
        wr64(fout, file_size);
        wr64(fout, file_size);
        wr64(fout, file_size * 8u);
        rewind(fin);
        size_t got;
        int werr = 0;
        while ((got = fread(iobuf, 1, winsz, fin)) > 0)
            if (fwrite(iobuf, 1, got, fout) != got) { werr = 1; break; }
        free(iobuf); fclose(fin);
        if (fclose(fout) || werr) return HUFF_ERR_IO;
        if (cfg->verbose)
            fprintf(stderr,
                "alphabet   : stored (coding would expand: %llu >= %llu bytes)\n"
                "original   : %llu bytes\n"
                "compressed : %llu bytes (header %d + payload %llu)\n"
                "ratio      : %.2f%%\n",
                (unsigned long long)(hdr_sz + payload),
                (unsigned long long)(HUFF_HDR_FIXED + file_size),
                (unsigned long long)file_size,
                (unsigned long long)(HUFF_HDR_FIXED + file_size),
                HUFF_HDR_FIXED, (unsigned long long)file_size,
                100.0 * (double)(HUFF_HDR_FIXED + file_size) / (double)file_size);
        return HUFF_OK;
    }
    int hw_hint, strategy; double p_long;
    pick_strategy(st_fr, g_len, n, n_syms, &hw_hint, &strategy, &p_long);
    /* ── Header ──────────────────────────────────────────────────────── */
    wr32(fout, HUFF_MAGIC);
    wr8 (fout, HUFF_VERSION);
    wr8 (fout, (uint8_t)(use_utf8 ? HUFF_F_UTF8 : 0));
    wr8 (fout, (uint8_t)strategy);
    wr8 (fout, (uint8_t)hw_hint);
    wr8 (fout, (uint8_t)maxlen);
    wr8 (fout, 0);
    wr16(fout, (uint16_t)n);
    wr64(fout, file_size);
    wr64(fout, n_syms);
    wr64(fout, comp_bits);
    { uint32_t prev = 0;
      for (int i = 0; i < n; i++) { wrv(fout, st_cp[i] - prev); wr8(fout, g_len[i]); prev = st_cp[i]; } }
    long hdr_bytes = ftell(fout);
    /* ── Pass 2 ──────────────────────────────────────────────────────── */
    rewind(fin);
    huff_bs_t bs;
    if (huff_bs_open_write(&bs, fout, winsz) != HUFF_OK) {
        free(iobuf); fclose(fin); fclose(fout); return HUFF_ERR_MEM;
    }
    if (!use_utf8) {
        size_t got;
        while ((got = fread(iobuf, 1, winsz, fin)) > 0)
            for (size_t i = 0; i < got; i++) {
                int ix = b_ix[iobuf[i]];
                huff_bs_write(&bs, g_codes[ix].bits, g_codes[ix].len);
            }
    } else {
        carry = 0;
        for (;;) {
            size_t got = fread(iobuf + carry, 1, winsz - carry, fin);
            if (got == 0 && carry == 0) break;
            size_t avail = carry + got, i = 0;
            while (i < avail) {
                uint32_t cp; int k = huff_utf8_decode(iobuf + i, avail - i, &cp);
                if (k == 0 && got != 0) break;
                if (k <= 0) { cp = HUFF_CP_ESCAPE + iobuf[i]; k = 1; }
                int ix = st_find(cp);
                huff_bs_write(&bs, g_codes[ix].bits, g_codes[ix].len);
                i += (size_t)k;
            }
            carry = avail - i;
            if (carry) memmove(iobuf, iobuf + i, carry);
            if (got == 0) { carry = 0; break; }
        }
    }
    huff_bs_close(&bs);
    int werr = bs.err;
    free(iobuf); fclose(fin);
    if (fclose(fout) || werr) return HUFF_ERR_IO;
    if (cfg->verbose) {
        char ub[32];
        if (est_u < 0) snprintf(ub, sizeof ub, "n/a");
        else           snprintf(ub, sizeof ub, "%.0f B", est_u);
        fprintf(stderr,
            "alphabet   : %s   (est: utf8 %s vs byte %.0f B)\n"
            "symbols    : %d unique, %llu emitted (escapes %llu, multibyte %llu)\n"
            "code length: max %d (limit %d)\n"
            "strategy   : %s  hw=%d  P(len>hw)=%.4f%%\n"
            "original   : %llu bytes\n"
            "compressed : %llu bytes (header %ld + payload %llu)\n"
            "ratio      : %.2f%%\n",
            use_utf8 ? "utf8" : "byte", ub, est_b,
            n, (unsigned long long)n_syms,
            (unsigned long long)n_escape, (unsigned long long)n_multi,
            maxlen, limit,
            huff_strategy_name(strategy), hw_hint, 100.0 * p_long,
            (unsigned long long)file_size,
            (unsigned long long)((uint64_t)hdr_bytes + payload),
            hdr_bytes, (unsigned long long)payload,
            100.0 * (double)((uint64_t)hdr_bytes + payload) / (double)file_size);
    }
    return HUFF_OK;
}