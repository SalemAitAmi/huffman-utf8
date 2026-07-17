#include "huffman.h"
/*  Static LUT.  Nothing here calls malloc.
 *
 *  primary[1<<hw]          : direct symbol | EXT pointer | SLOW marker
 *  ext[HUFF_EXT_ENTRIES]   : bump-allocated arena of sub-tables
 *  canonical tables        : the shared fallback for sparse prefixes AND
 *                            the overflow valve when the arena is full,
 *                            which is what makes this builder infallible.
 *
 *  Primary entry encoding for EXT:
 *      val = absolute arena offset (arena <= 65536 => fits uint16)
 *      len = sub-table width w_p  (the consumed width is always hw)
 *  => the hot path does two loads and zero pointer chases.              */
static huff_lut_t g_lut;                             /* ~300 KiB .bss */
static uint8_t    s_rem[HUFF_PRIMARY_MAX];
static uint16_t   s_cnt[HUFF_PRIMARY_MAX];
huff_lut_t *huff_lut_instance(void) { return &g_lut; }
size_t huff_lut_static_bytes(void)
{ return sizeof g_lut + sizeof s_rem + sizeof s_cnt; }
/* ── Canonical (Moffat–Turpin) tables ─────────────────────────────────── */
void huff_canon_init(huff_lut_t *L, const uint8_t *len, int nsym)
{
    memset(L->count, 0, sizeof L->count);
    int mxl = 0;
    for (int s = 0; s < nsym; s++) { L->count[len[s]]++; if (len[s] > mxl) mxl = len[s]; }
    L->maxlen = mxl ? mxl : 1;
    int32_t code = 0, idx = 0;
    for (int l = 1; l <= L->maxlen; l++) {
        L->first_code[l] = code;
        L->first_idx [l] = idx;
        code = (code + L->count[l]) << 1;
        idx += L->count[l];
    }
    int k = 0;
    for (int l = 1; l <= L->maxlen; l++)
        for (int s = 0; s < nsym; s++)
            if (len[s] == l) L->sorted[k++] = (uint16_t)s;
}
/*  Stream is LSB-first; canonical compare needs MSB-first.  Reverse the
 *  whole maxlen-bit window once: the first l stream bits, MSB-first, are
 *  then just  r >> (maxlen - l).                                         */
int huff_canon_decode(const huff_lut_t *L, huff_bs_t *bs)
{
    uint32_t w = (uint32_t)huff_bs_peek(bs, L->maxlen);
    uint32_t r = huff_bit_reverse(w, L->maxlen);
    for (int l = 1; l <= L->maxlen; l++) {
        int32_t c = (int32_t)(r >> (L->maxlen - l));
        int32_t d = c - L->first_code[l];
        if (d >= 0 && d < L->count[l]) {
            huff_bs_skip(bs, l);
            return L->sorted[L->first_idx[l] + d];
        }
    }
    huff_bs_skip(bs, 1);                 /* corrupt stream: make progress */
    return -1;
}
/* ── Builder ──────────────────────────────────────────────────────────── */
int huff_lut_build(huff_lut_t *L, const uint8_t *len, const huff_code_t *codes,
                   int nsym, int hw, int force_canon)
{
    huff_canon_init(L, len, nsym);
    L->nsym = nsym;
    L->n_ext = L->n_slow = L->ext_used = 0;
    L->p_ext = L->p_slow = 0.0;
    if (nsym <= 1) {                                  /* single symbol */
        L->hw = 1; L->strategy = HUFF_S_FLAT;
        L->primary[0].val = 0; L->primary[0].len = 1; L->primary[0].flags = 0;
        L->primary[1] = L->primary[0];
        L->bytes = 2 * sizeof(huff_lut_entry_t);
        return HUFF_OK;
    }
    if (force_canon) {                                /* no LUT at all */
        L->hw = 1; L->strategy = HUFF_S_CANON;
        L->primary[0].val = L->primary[1].val = 0;
        L->primary[0].len = L->primary[1].len = 0;
        L->primary[0].flags = L->primary[1].flags = HUFF_LUT_SLOW;
        L->n_slow = 2; L->p_slow = 1.0;
        L->bytes = sizeof L->sorted[0] * (size_t)nsym;
        return HUFF_OK;
    }
    if (hw < HUFF_MIN_HWIDTH) hw = HUFF_MIN_HWIDTH;
    if (hw > HUFF_MAX_HWIDTH) hw = HUFF_MAX_HWIDTH;
    if (hw > L->maxlen)       hw = L->maxlen;
    L->hw = hw;
    const uint32_t psz = 1u << hw;
    memset(s_rem, 0, psz);
    memset(s_cnt, 0, psz * sizeof s_cnt[0]);
    /* survey the long codes */
    for (int s = 0; s < nsym; s++) {
        if (codes[s].len <= (uint8_t)hw) continue;
        uint32_t pfx = codes[s].bits & (psz - 1);
        uint8_t  rl  = (uint8_t)(codes[s].len - hw);
        if (rl > s_rem[pfx]) s_rem[pfx] = rl;
        s_cnt[pfx]++;
    }
    /* default: SLOW (also the safe state for an incomplete code) */
    for (uint32_t i = 0; i < psz; i++) {
        L->primary[i].val = 0; L->primary[i].len = 0;
        L->primary[i].flags = HUFF_LUT_SLOW;
    }
    /* short codes: replicate */
    for (int s = 0; s < nsym; s++) {
        if (codes[s].len > (uint8_t)hw) continue;
        uint32_t c = codes[s].bits, reps = 1u << (hw - codes[s].len);
        for (uint32_t r = 0; r < reps; r++) {
            huff_lut_entry_t *e = &L->primary[c | (r << codes[s].len)];
            e->val = (uint16_t)s; e->len = codes[s].len; e->flags = 0;
        }
    }
    /* sub-tables: dynamic width, replication cap, arena cap -> else SLOW */
    for (uint32_t p = 0; p < psz; p++) {
        if (!s_rem[p]) continue;
        uint32_t w = s_rem[p], slots = 1u << w;
        int ok = (slots <= HUFF_EXT_MAX_SLOTS) &&
                 (slots <= (uint32_t)s_cnt[p] * HUFF_EXT_MAX_REPL) &&
                 (L->ext_used + slots <= HUFF_EXT_ENTRIES);
        if (ok) {
            L->primary[p].val   = (uint16_t)L->ext_used;
            L->primary[p].len   = (uint8_t)w;
            L->primary[p].flags = HUFF_LUT_EXT;
            L->ext_used += slots;
            L->n_ext++;
        } else {
            L->primary[p].flags = HUFF_LUT_SLOW;
            L->n_slow++;
        }
    }
    /* fill sub-tables */
    for (int s = 0; s < nsym; s++) {
        if (codes[s].len <= (uint8_t)hw) continue;
        uint32_t pfx = codes[s].bits & (psz - 1);
        huff_lut_entry_t *pe = &L->primary[pfx];
        if (!(pe->flags & HUFF_LUT_EXT)) continue;     /* slow path */
        uint32_t base = pe->val, w = pe->len;
        uint32_t rem  = codes[s].bits >> hw;
        uint32_t rlen = (uint32_t)codes[s].len - (uint32_t)hw;
        uint32_t reps = 1u << (w - rlen);
        for (uint32_t r = 0; r < reps; r++) {
            huff_lut_entry_t *e = &L->ext[base + (rem | (r << rlen))];
            e->val = (uint16_t)s; e->len = (uint8_t)rlen; e->flags = 0;
        }
    }
    /* Kraft-weighted probabilities: each primary slot owns 2^-hw of the
     * code space, so these are exact for an ideal code.                 */
    L->p_ext   = (double)L->n_ext  / (double)psz;
    L->p_slow  = (double)L->n_slow / (double)psz;
    L->bytes   = (size_t)(psz + L->ext_used) * sizeof(huff_lut_entry_t);
    L->strategy = (L->n_ext || L->n_slow) ? HUFF_S_EXT : HUFF_S_FLAT;
    return HUFF_OK;
}