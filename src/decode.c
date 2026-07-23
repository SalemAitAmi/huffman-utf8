#include "huffman.h"
/* ── LE readers ───────────────────────────────────────────────────────── */
static int rd8 (FILE *f, uint8_t  *v){ int c = fgetc(f); if (c == EOF) return -1; *v = (uint8_t)c; return 0; }
static int rd16(FILE *f, uint16_t *v){ uint8_t b[2]; if (fread(b,1,2,f)!=2) return -1; *v=(uint16_t)(b[0]|(b[1]<<8)); return 0; }
static int rd32(FILE *f, uint32_t *v){ uint8_t b[4]; if (fread(b,1,4,f)!=4) return -1; *v=0; for(int i=0;i<4;i++) *v|=(uint32_t)b[i]<<(i*8); return 0; }
static int rd64(FILE *f, uint64_t *v){ uint8_t b[8]; if (fread(b,1,8,f)!=8) return -1; *v=0; for(int i=0;i<8;i++) *v|=(uint64_t)b[i]<<(i*8); return 0; }
static int rdv (FILE *f, uint32_t *v)
{ uint32_t r=0; int sh=0; for (int i=0;i<5;i++){ uint8_t b; if (rd8(f,&b)) return -1;
  r |= (uint32_t)(b & 0x7Fu) << sh; if (!(b & 0x80u)) { *v = r; return 0; } sh += 7; } return -1; }
static huff_hdr_t g_hdr;
static huff_code_t g_codes[HUFF_MAX_SYMBOLS];
huff_hdr_t *huff_hdr_scratch(void) { return &g_hdr; }
/* ═══ Header ══════════════════════════════════════════════════════════ */
int huff_read_header(FILE *fp, huff_hdr_t *h)
{
    uint32_t magic; uint8_t pad;
    if (rd32(fp,&magic) || rd8(fp,&h->version) || rd8(fp,&h->flags) ||
        rd8(fp,&h->strategy) || rd8(fp,&h->hw_hint) || rd8(fp,&h->maxlen) || rd8(fp,&pad) ||
        rd16(fp,&h->nsym) || rd64(fp,&h->orig_bytes) ||
        rd64(fp,&h->n_symbols) || rd64(fp,&h->comp_bits))
        return HUFF_ERR_IO;
    if (magic != HUFF_MAGIC)   { fprintf(stderr, "decode: bad magic\n");            return HUFF_ERR_FMT; }
    if (h->version != HUFF_VERSION) { fprintf(stderr, "decode: version %u unsupported (need %d)\n",
                                              h->version, HUFF_VERSION); return HUFF_ERR_FMT; }
    if (h->flags & ~(unsigned)HUFF_F_KNOWN) {
        fprintf(stderr, "decode: unknown header flags 0x%02X\n", h->flags);
        return HUFF_ERR_FMT;                    /* never silently mis-decode */
    }
    if ((h->flags & HUFF_F_STORED) && h->nsym) {
        fprintf(stderr, "decode: stored block must carry no symbol table\n");
        return HUFF_ERR_FMT;
    }
    if (h->nsym > HUFF_MAX_SYMBOLS) { fprintf(stderr, "decode: nsym %u > cap\n", h->nsym); return HUFF_ERR_ALPHA; }
    uint32_t prev = 0;
    for (int i = 0; i < h->nsym; i++) {
        uint32_t d; uint8_t l;
        if (rdv(fp, &d) || rd8(fp, &l)) return HUFF_ERR_IO;
        if (!l || l > HUFF_MAX_CODE_LEN) return HUFF_ERR_FMT;
        prev += d; h->cp[i] = prev; h->len[i] = l;
    }
    return HUFF_OK;
}
/* ═══ Shared prologue ═════════════════════════════════════════════════ */
static int open_pair(const char *in, const char *out, huff_hdr_t *h,
                     FILE **fin, FILE **fout)
{
    *fin = fopen(in, "rb");
    if (!*fin) { fprintf(stderr, "decode: cannot open %s\n", in); return HUFF_ERR_IO; }
    int rc = huff_read_header(*fin, h);
    if (rc) { fclose(*fin); return rc; }
    *fout = fopen(out, "wb");
    if (!*fout) { fclose(*fin); return HUFF_ERR_IO; }
    return HUFF_OK;
}

static int copy_n(FILE *fi, FILE *fo, uint64_t n, size_t winsz)
{
    uint8_t *b = (uint8_t *)malloc(winsz);
    if (!b) return HUFF_ERR_MEM;
    while (n) {
        size_t want = (n < (uint64_t)winsz) ? (size_t)n : winsz;
        size_t got  = fread(b, 1, want, fi);
        if (!got) { free(b); return HUFF_ERR_IO; }
        if (fwrite(b, 1, got, fo) != got) { free(b); return HUFF_ERR_IO; }
        n -= got;
    }
    free(b);
    return HUFF_OK;
}
/* ═══ LUT / canonical decoder (one unified hot loop) ══════════════════ */
static int decode_tabled(const char *in, const char *out,
                         const huff_cfg_t *cfg, int force_canon)
{
    huff_hdr_t *h = &g_hdr;
    FILE *fin, *fout;
    int rc = open_pair(in, out, h, &fin, &fout);
    if (rc) return rc;
    if (h->n_symbols == 0) { fclose(fin); fclose(fout); return HUFF_OK; }
    huff_gen_canonical(h->len, h->nsym, g_codes);
    int hw = cfg->hwidth ? cfg->hwidth : h->hw_hint;
    if (h->strategy == HUFF_S_CANON && !cfg->hwidth) force_canon = 1;
    huff_lut_t *L = huff_lut_instance();
    rc = huff_lut_build(L, h->len, g_codes, h->nsym, hw, force_canon);
    if (rc) { fclose(fin); fclose(fout); return rc; }

    size_t winsz = cfg->winsz ? cfg->winsz : HUFF_DEFAULT_WINSZ;
    if (h->flags & HUFF_F_STORED) {
        rc = copy_n(fin, fout, h->orig_bytes, winsz);
        fclose(fin); fclose(fout);
        if (cfg->verbose)
            fprintf(stderr, "method     : stored (no coding)\noutput     : %llu bytes\n",
                    (unsigned long long)h->orig_bytes);
        return rc;
    }
    if (h->n_symbols == 0) { fclose(fin); fclose(fout); return HUFF_OK; }

    huff_bs_t bs;
    if (huff_bs_open_read(&bs, fin, winsz) != HUFF_OK) { fclose(fin); fclose(fout); return HUFF_ERR_MEM; }
    uint8_t *wbuf = (uint8_t *)malloc(winsz + 8);
    if (!wbuf) { huff_bs_close(&bs); fclose(fin); fclose(fout); return HUFF_ERR_MEM; }
    const huff_lut_entry_t *P = L->primary, *E = L->ext;
    const int phw   = L->hw;
    const int utf8  = (h->flags & HUFF_F_UTF8) != 0;
    const uint32_t *cpmap = h->cp;
    size_t wp = 0; uint64_t decoded = 0, nbytes = 0;
    for (uint64_t k = 0; k < h->n_symbols; k++) {
        huff_lut_entry_t e = P[huff_bs_peek(&bs, phw)];
        unsigned ix;
        if (HUFF_LIKELY(e.flags == 0)) {                  /* direct */
            ix = e.val; huff_bs_skip(&bs, e.len);
        } else if (e.flags & HUFF_LUT_EXT) {              /* sub-table */
            huff_bs_skip(&bs, phw);
            huff_lut_entry_t e2 = E[e.val + huff_bs_peek(&bs, e.len)];
            ix = e2.val; huff_bs_skip(&bs, e2.len);
        } else {                                          /* shared slow path */
            int r = huff_canon_decode(L, &bs);
            if (r < 0) { rc = HUFF_ERR_FMT; break; }
            ix = (unsigned)r;
        }
        int nb = huff_sym_emit(utf8, cpmap[ix], wbuf + wp);
        wp += (size_t)nb; nbytes += (uint64_t)nb; decoded++;
        if (wp + 4 > winsz) { fwrite(wbuf, 1, wp, fout); wp = 0; }
    }
    if (wp) fwrite(wbuf, 1, wp, fout);
    free(wbuf);
    huff_bs_close(&bs);
    fclose(fin); fclose(fout);
    /*  NOTE: we report, we do not guard.  A coder that deletes or refuses
     *  to write its output on mismatch hides exactly the bugs the external
     *  diff harness exists to find.                                      */
    if (nbytes != h->orig_bytes || decoded != h->n_symbols)
        fprintf(stderr, "decode: WARNING size mismatch (%llu/%llu bytes, %llu/%llu symbols)\n",
                (unsigned long long)nbytes, (unsigned long long)h->orig_bytes,
                (unsigned long long)decoded, (unsigned long long)h->n_symbols);
    if (cfg->verbose) {
        fprintf(stderr,
            "method     : %s  hw=%d  maxlen=%d  (header hint: %s hw=%d)\n"
            "tables     : primary %u entries, %u sub-tables / %u entries, %u slow prefixes\n"
            "             %zu bytes live, %zu bytes static\n"
            "P(ext)     : %.4f%%   P(slow): %.4f%%   (Kraft-weighted)\n"
            "output     : %llu bytes / %llu symbols (%s alphabet)\n",
            huff_strategy_name(L->strategy), L->hw, L->maxlen,
            huff_strategy_name(h->strategy), h->hw_hint, 
            1u << L->hw, L->n_ext, L->ext_used, L->n_slow,
            L->bytes, huff_lut_static_bytes(),
            100.0 * L->p_ext, 100.0 * L->p_slow,
            (unsigned long long)nbytes, (unsigned long long)decoded,
            utf8 ? "utf8" : "byte");
    }
    return rc;
}
int huff_decode_lut  (const char *i, const char *o, const huff_cfg_t *c){ return decode_tabled(i,o,c,0); }
int huff_decode_canon(const char *i, const char *o, const huff_cfg_t *c){ return decode_tabled(i,o,c,1); }
/* ═══ Bitwise tree-walk decoder (independent oracle) ══════════════════ */
int huff_decode_bitwise(const char *in, const char *out, const huff_cfg_t *cfg)
{
    huff_hdr_t *h = &g_hdr;
    FILE *fin, *fout;
    int rc = open_pair(in, out, h, &fin, &fout);
    if (rc) return rc;
    if (h->n_symbols == 0) { fclose(fin); fclose(fout); return HUFF_OK; }
    huff_gen_canonical(h->len, h->nsym, g_codes);
    huff_tree_t *T = huff_tree_scratch();
    int root = huff_rebuild_tree(g_codes, h->nsym, T);

    size_t winsz = cfg->winsz ? cfg->winsz : HUFF_DEFAULT_WINSZ;
    if (h->flags & HUFF_F_STORED) {
        rc = copy_n(fin, fout, h->orig_bytes, winsz);
        fclose(fin); fclose(fout);
        if (cfg->verbose)
            fprintf(stderr, "method     : stored (no coding)\noutput     : %llu bytes\n",
                    (unsigned long long)h->orig_bytes);
        return rc;
    }
    if (h->n_symbols == 0) { fclose(fin); fclose(fout); return HUFF_OK; }

    huff_bs_t bs;
    huff_bs_open_read(&bs, fin, winsz);
    uint8_t *wbuf = (uint8_t *)malloc(winsz + 8);
    if (!wbuf) { huff_bs_close(&bs); fclose(fin); fclose(fout); return HUFF_ERR_MEM; }
    const int utf8 = (h->flags & HUFF_F_UTF8) != 0;
    size_t wp = 0; uint64_t nbytes = 0;
    for (uint64_t k = 0; k < h->n_symbols; k++) {
        int cur = root;
        for (;;) {
            int bit = (int)huff_bs_read(&bs, 1);
            int nx = bit ? T->n[cur].right : T->n[cur].left;
            if (nx == HUFF_NIL) { rc = HUFF_ERR_FMT; goto done; }
            cur = nx;
            if (T->n[cur].left == HUFF_NIL && T->n[cur].right == HUFF_NIL) break;
        }
        int nb = huff_sym_emit(utf8, h->cp[T->n[cur].sym], wbuf + wp);
        wp += (size_t)nb; nbytes += (uint64_t)nb;
        if (wp + 4 > winsz) { fwrite(wbuf, 1, wp, fout); wp = 0; }
    }
done:
    if (wp) fwrite(wbuf, 1, wp, fout);
    free(wbuf);
    huff_bs_close(&bs);
    fclose(fin); fclose(fout);
    if (!rc && nbytes != h->orig_bytes)
        fprintf(stderr, "decode: WARNING size mismatch (%llu/%llu)\n",
                (unsigned long long)nbytes, (unsigned long long)h->orig_bytes);
    if (cfg->verbose) fprintf(stderr, "method     : bitwise (tree walk)\n"
                                      "output     : %llu bytes\n", (unsigned long long)nbytes);
    return rc;
}
int huff_decode(const char *in, const char *out, const huff_cfg_t *cfg)
{
    switch (cfg->method) {
        case HUFF_M_BITWISE: return huff_decode_bitwise(in, out, cfg);
        case HUFF_M_CANON:   return huff_decode_canon  (in, out, cfg);
        default:             return huff_decode_lut    (in, out, cfg);
    }
}