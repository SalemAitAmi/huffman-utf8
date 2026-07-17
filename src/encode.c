#include "huffman.h"
#include <math.h>
/* ── LE writers ───────────────────────────────────────────────────────── */
static int wr8 (FILE *f, uint8_t  v){ return fputc(v, f) == EOF ? -1 : 0; }
static int wr16(FILE *f, uint16_t v){ uint8_t b[2]={(uint8_t)v,(uint8_t)(v>>8)}; return fwrite(b,1,2,f)==2?0:-1; }
static int wr32(FILE *f, uint32_t v){ uint8_t b[4]; for(int i=0;i<4;i++) b[i]=(uint8_t)(v>>(i*8)); return fwrite(b,1,4,f)==4?0:-1; }
static int wr64(FILE *f, uint64_t v){ uint8_t b[8]; for(int i=0;i<8;i++) b[i]=(uint8_t)(v>>(i*8)); return fwrite(b,1,8,f)==8?0:-1; }
static int wrv (FILE *f, uint32_t v){ while (v>=0x80u){ if (wr8(f,(uint8_t)((v&0x7Fu)|0x80u))) return -1; v>>=7; } return wr8(f,(uint8_t)v); }
static int vlen(uint32_t v){ int n=1; while (v>=0x80u){ v>>=7; n++; } return n; }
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
static int st_n, st_of;
static inline size_t hsh(uint32_t cp)
{ return (size_t)((cp * 2654435761u) >> (32 - 13)) & (HUFF_HASH_SIZE - 1); }
static void st_reset(void)
{
    memset(a_cnt, 0, sizeof a_cnt);
    memset(h_cnt, 0, sizeof h_cnt);
    memset(b_cnt, 0, sizeof b_cnt);
    for (int i = 0; i < HUFF_HASH_SIZE; i++) h_key[i] = ST_EMPTY;
    st_n = 0; st_of = 0;
}
static inline void st_bump(uint32_t cp)
{
    if (cp < 128u) { if (!a_cnt[cp]++) { if (++st_n > HUFF_MAX_SYMBOLS) st_of = 1; } return; }
    size_t s = hsh(cp);
    for (;;) {
        if (h_key[s] == cp)       { h_cnt[s]++; return; }
        if (h_key[s] == ST_EMPTY) {
            if (++st_n > HUFF_MAX_SYMBOLS) { st_of = 1; st_n = HUFF_MAX_SYMBOLS; return; }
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
    uint64_t b = 36; uint32_t prev = 0;
    for (int i = 0; i < n; i++) { b += (uint64_t)vlen(cp[i] - prev) + 1; prev = cp[i]; }
    return b;
}
/* ── Strategy selection (we have exact frequencies — use them) ────────── */
static void pick_strategy(const uint64_t *fr, const uint8_t *len, int n,
                          uint64_t N, int *hw_out, int *strat_out, double *pext_out)
{
    int maxlen = huff_max_code_len(len, n);
    if (n <= 1) { *hw_out = 1; *strat_out = HUFF_S_FLAT; *pext_out = 0; return; }
    if (maxlen <= HUFF_FLAT_MAX) {               /* single flat table */
        *hw_out = maxlen; *strat_out = HUFF_S_FLAT; *pext_out = 0.0; return;
    }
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
    /* a LUT whose build dominates the decode is a pessimisation */
    double canon_cost = (double)N * c_canon;
    if (canon_cost < best) { *hw_out = 1; *strat_out = HUFF_S_CANON; *pext_out = 1.0; return; }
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
        for (size_t i = carry; i < avail; i++) b_cnt[iobuf[i]]++;  /* bytes always */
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
    if (want_utf8 && carry) {                               /* EOF mid-sequence */
        for (size_t j = 0; j < carry; j++) { st_bump(HUFF_CP_ESCAPE + iobuf[j]); n_cp++; n_escape++; }
    }
    /* ── Empty file ──────────────────────────────────────────────────── */
    if (file_size == 0) {
        free(iobuf); fclose(fin);
        FILE *fo = fopen(out, "wb");
        if (!fo) return HUFF_ERR_IO;
        wr32(fo, HUFF_MAGIC); wr8(fo, HUFF_VERSION); wr8(fo, 0);
        wr8(fo, HUFF_S_FLAT); wr8(fo, 1); wr8(fo, 0); wr8(fo, 0);
        wr16(fo, 0); wr64(fo, 0); wr64(fo, 0); wr64(fo, 0);
        fclose(fo);
        return HUFF_OK;
    }
    /* ── Pick the alphabet (the whole point of two passes) ───────────── */
    int n_byte = 0;
    for (int i = 0; i < 256; i++) if (b_cnt[i]) n_byte++;
    int use_utf8 = 0; double est_u = 0, est_b = 0;
    {
        uint32_t bcp[256]; uint64_t bfr[256];
        int k = 0;
        for (int i = 0; i < 256; i++) if (b_cnt[i]) { bcp[k] = (uint32_t)i; bfr[k] = b_cnt[i]; k++; }
        double Hb = entropy(bfr, k, file_size);
        est_b = (double)hdr_est(bcp, k) + (double)file_size * Hb / 8.0;
    }
    if (want_utf8 && !st_of && n_multi > 0) {
        /* materialise the dense table to estimate */
        int k = 0;
        for (uint32_t c = 0; c < 128; c++) if (a_cnt[c]) { st_cp[k]=c; st_fr[k]=a_cnt[c]; k++; }
        for (int s = 0; s < HUFF_HASH_SIZE; s++) if (h_key[s]!=ST_EMPTY) { st_cp[k]=h_key[s]; st_fr[k]=h_cnt[s]; k++; }
        st_sort(k);
        double Hu = entropy(st_fr, k, n_cp);
        est_u = (double)hdr_est(st_cp, k) + (double)n_cp * Hu / 8.0;
        st_n = k;
        use_utf8 = (est_u < est_b);
    }
    if (cfg->alphabet == HUFF_ALPHA_UTF8) {
        if (st_of) { free(iobuf); fclose(fin);
            fprintf(stderr, "encode: alphabet overflow (>%d code points); "
                            "rebuild with -DHUFF_MAX_SYMBOLS=N\n", HUFF_MAX_SYMBOLS);
            return HUFF_ERR_ALPHA; }
        use_utf8 = 1;
    }
    if (cfg->alphabet == HUFF_ALPHA_BYTE) use_utf8 = 0;
    /* ── Build the dense alphabet ────────────────────────────────────── */
    int n;
    uint64_t n_syms;
    if (use_utf8) {
        if (st_n == 0) { /* recompute if we skipped the estimate */
            int k = 0;
            for (uint32_t c = 0; c < 128; c++) if (a_cnt[c]) { st_cp[k]=c; st_fr[k]=a_cnt[c]; k++; }
            for (int s = 0; s < HUFF_HASH_SIZE; s++) if (h_key[s]!=ST_EMPTY) { st_cp[k]=h_key[s]; st_fr[k]=h_cnt[s]; k++; }
            st_sort(k); st_n = k;
        }
        n = st_n; n_syms = n_cp;
        for (int i = 0; i < n; i++) {
            uint32_t cp = st_cp[i];
            if (cp < 128u) a_ix[cp] = (uint16_t)i;
            else { size_t s = hsh(cp); while (h_key[s] != cp) s = (s+1)&(HUFF_HASH_SIZE-1); h_ix[s] = (uint16_t)i; }
        }
    } else {
        n = 0;
        for (int i = 0; i < 256; i++) if (b_cnt[i]) { st_cp[n]=(uint32_t)i; st_fr[n]=b_cnt[i]; b_ix[i]=(uint16_t)n; n++; }
        n_syms = file_size;
    }
    /* ── Lengths, limiting, canonical codes ──────────────────────────── */
    int limit = cfg->limit > 0 ? cfg->limit : HUFF_MAX_CODE_LEN;
    int rc = huff_build_lengths(st_fr, n, g_len, limit);
    if (rc) { free(iobuf); fclose(fin); return rc; }
    huff_gen_canonical(g_len, n, g_codes);
    int maxlen = huff_max_code_len(g_len, n);
    uint64_t comp_bits = 0;
    for (int i = 0; i < n; i++) comp_bits += st_fr[i] * (uint64_t)g_len[i];
    int hw_hint, strategy; double p_long;
    pick_strategy(st_fr, g_len, n, n_syms, &hw_hint, &strategy, &p_long);
    /* ── Header ──────────────────────────────────────────────────────── */
    FILE *fout = fopen(out, "wb");
    if (!fout) { free(iobuf); fclose(fin); return HUFF_ERR_IO; }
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
            if (got == 0) {
                for (size_t j = 0; j < carry; j++) {
                    int ix = st_find(HUFF_CP_ESCAPE + iobuf[j]);
                    huff_bs_write(&bs, g_codes[ix].bits, g_codes[ix].len);
                }
                break;
            }
        }
    }
    huff_bs_close(&bs);
    int werr = bs.err;
    free(iobuf); fclose(fin); fclose(fout);
    if (werr) return HUFF_ERR_IO;
    if (cfg->verbose) {
        static const char *SN[] = { "flat", "ext", "canon" };
        uint64_t payload = (comp_bits + 7) / 8;
        fprintf(stderr,
            "alphabet   : %s%s\n"
            "             est: utf8 %.0f B vs byte %.0f B\n"
            "symbols    : %d unique, %llu emitted (escapes %llu, multibyte %llu)\n"
            "code length: max %d (limit %d)\n"
            "strategy   : %s  hw=%d  P(len>hw)=%.4f%%\n"
            "original   : %llu bytes\n"
            "compressed : %llu bytes (header %ld + payload %llu)\n"
            "ratio      : %.2f%%\n",
            use_utf8 ? "utf8" : "byte", st_of ? " (utf8 alphabet overflowed)" : "",
            est_u, est_b,
            n, (unsigned long long)n_syms,
            (unsigned long long)n_escape, (unsigned long long)n_multi,
            maxlen, limit,
            SN[strategy], hw_hint, 100.0 * p_long,
            (unsigned long long)file_size,
            (unsigned long long)((uint64_t)hdr_bytes + payload),
            hdr_bytes, (unsigned long long)payload,
            100.0 * (double)((uint64_t)hdr_bytes + payload) / (double)file_size);
    }
    return HUFF_OK;
}