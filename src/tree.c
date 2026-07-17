#include "huffman.h"
/* ═══ Static scratch (no malloc) ══════════════════════════════════════ */
static huff_tree_t g_tree;                       /* 128 KiB */
static uint16_t    g_heap [HUFF_MAX_SYMBOLS + 1];
static uint16_t    g_depth[2 * HUFF_MAX_SYMBOLS];
static uint16_t    g_order[HUFF_MAX_SYMBOLS];
huff_tree_t *huff_tree_scratch(void) { return &g_tree; }
size_t huff_tree_static_bytes(void)
{ return sizeof g_tree + sizeof g_heap + sizeof g_depth + sizeof g_order; }
/* ═══ Bit reverse ═════════════════════════════════════════════════════ */
uint32_t huff_bit_reverse(uint32_t v, int len)
{
    if (len <= 0) return 0;
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    v = ((v >> 4) & 0x0F0F0F0Fu) | ((v & 0x0F0F0F0Fu) << 4);
    v = ((v >> 8) & 0x00FF00FFu) | ((v & 0x00FF00FFu) << 8);
    v = (v >> 16) | (v << 16);
    return v >> (32 - len);
}
int huff_ceil_log2(int n) { int b = 0; while ((1 << b) < n) b++; return b; }
int huff_max_code_len(const uint8_t *len, int n)
{ int m = 0; for (int i = 0; i < n; i++) if (len[i] > m) m = len[i]; return m; }
/* ═══ Min-heap over node indices (deterministic tie-break) ════════════ */
static int hless(const huff_tree_t *T, uint16_t a, uint16_t b)
{
    if (T->n[a].freq != T->n[b].freq) return T->n[a].freq < T->n[b].freq;
    return a < b;                                   /* reproducible output */
}
static void hpush(huff_tree_t *T, int *hn, uint16_t x)
{
    int i = (*hn)++;
    g_heap[i] = x;
    while (i > 0) {
        int p = (i - 1) / 2;
        if (!hless(T, g_heap[i], g_heap[p])) break;
        uint16_t t = g_heap[p]; g_heap[p] = g_heap[i]; g_heap[i] = t;
        i = p;
    }
}
static uint16_t hpop(huff_tree_t *T, int *hn)
{
    uint16_t top = g_heap[0];
    g_heap[0] = g_heap[--(*hn)];
    int i = 0;
    for (;;) {
        int m = i, l = 2*i + 1, r = 2*i + 2;
        if (l < *hn && hless(T, g_heap[l], g_heap[m])) m = l;
        if (r < *hn && hless(T, g_heap[r], g_heap[m])) m = r;
        if (m == i) break;
        uint16_t t = g_heap[m]; g_heap[m] = g_heap[i]; g_heap[i] = t;
        i = m;
    }
    return top;
}
/* ═══ Code lengths ════════════════════════════════════════════════════ */
/*  Depth is computed top-down over the creation order: every parent is
 *  created after both of its children, so parent index > child index and
 *  a single reverse scan suffices.  (The original recursive DFS could
 *  recurse 4095 deep on an adversarial alphabet.)                       */
int huff_build_lengths(const uint64_t *freq, int n, uint8_t *len, int limit)
{
    if (n <= 0) return HUFF_OK;
    if (n == 1) { len[0] = 1; return HUFF_OK; }
    if (n > HUFF_MAX_SYMBOLS) return HUFF_ERR_ALPHA;
    huff_tree_t *T = &g_tree;
    T->used = 0;
    for (int i = 0; i < n; i++) {
        huff_node_t *nd = &T->n[T->used++];
        nd->freq = freq[i]; nd->left = nd->right = HUFF_NIL;
        nd->sym = (uint16_t)i; nd->pad_ = 0;
    }
    int hn = 0;
    for (int i = 0; i < n; i++) hpush(T, &hn, (uint16_t)i);
    while (hn > 1) {
        uint16_t a = hpop(T, &hn), b = hpop(T, &hn);
        uint16_t p = (uint16_t)T->used++;
        T->n[p].freq = T->n[a].freq + T->n[b].freq;
        T->n[p].left = a; T->n[p].right = b;
        T->n[p].sym = 0; T->n[p].pad_ = 0;
        hpush(T, &hn, p);
    }
    T->root = (int)hpop(T, &hn);                 /* == T->used - 1 */
    g_depth[T->root] = 0;
    for (int i = T->used - 1; i >= 0; i--) {
        if (T->n[i].left == HUFF_NIL) continue;  /* leaf */
        g_depth[T->n[i].left]  = (uint16_t)(g_depth[i] + 1);
        g_depth[T->n[i].right] = (uint16_t)(g_depth[i] + 1);
    }
    for (int i = 0; i < n; i++)
        len[i] = g_depth[i] > 255 ? 255 : (uint8_t)g_depth[i];
    if (limit <= 0 || limit > HUFF_MAX_CODE_LEN) limit = HUFF_MAX_CODE_LEN;
    return huff_limit_lengths(len, freq, n, limit);
}
/* ═══ Length limiting — Kraft repair ══════════════════════════════════ */
/*  1. clamp everything to L
 *  2. while sum 2^(L-l) > 2^L : lengthen the least-frequent symbol
 *  3. while sum < 2^L         : shorten the most-frequent symbol that fits
 *  Terminates at equality (a complete code).  Within ~0.1% of
 *  package-merge on real corpora; package-merge is the optimal drop-in. */
static void sort_idx_by_freq(const uint64_t *fr, int n)          /* ascending */
{
    for (int i = 0; i < n; i++) g_order[i] = (uint16_t)i;
    /* heapsort: build max-heap on (freq,idx), pop to the tail */
    #define KEY_LT(a,b) (fr[a] != fr[b] ? fr[a] < fr[b] : (a) < (b))
    for (int s = n/2 - 1; s >= 0; s--) {
        int i = s;
        for (;;) {
            int l = 2*i+1, r = l+1, m = i;
            if (l < n && KEY_LT(g_order[m], g_order[l])) m = l;
            if (r < n && KEY_LT(g_order[m], g_order[r])) m = r;
            if (m == i) break;
            uint16_t t = g_order[m]; g_order[m] = g_order[i]; g_order[i] = t;
            i = m;
        }
    }
    for (int e = n - 1; e > 0; e--) {
        uint16_t t = g_order[0]; g_order[0] = g_order[e]; g_order[e] = t;
        int i = 0;
        for (;;) {
            int l = 2*i+1, r = l+1, m = i;
            if (l < e && KEY_LT(g_order[m], g_order[l])) m = l;
            if (r < e && KEY_LT(g_order[m], g_order[r])) m = r;
            if (m == i) break;
            uint16_t t2 = g_order[m]; g_order[m] = g_order[i]; g_order[i] = t2;
            i = m;
        }
    }
    #undef KEY_LT
}
int huff_limit_lengths(uint8_t *len, const uint64_t *freq, int n, int L)
{
    if (n <= 1) { if (n == 1) len[0] = 1; return HUFF_OK; }
    int need = huff_ceil_log2(n);
    if (L < need) L = need;
    if (L > HUFF_MAX_CODE_LEN) L = HUFF_MAX_CODE_LEN;
    for (int i = 0; i < n; i++) if (len[i] > L) len[i] = (uint8_t)L;
    uint64_t one = 1ULL << L, kr = 0;
    for (int i = 0; i < n; i++) kr += 1ULL << (L - len[i]);
    if (kr == one) return HUFF_OK;
    sort_idx_by_freq(freq, n);
    /* lengthen the cheapest symbols until we fit under the Kraft budget */
    for (int i = 0; i < n && kr > one; ) {
        int s = g_order[i];
        if (len[s] >= L) { i++; continue; }
        kr -= 1ULL << (L - len[s] - 1);
        len[s]++;
    }
    /* reclaim slack: shorten the most valuable symbols that still fit.
     * slack is always a multiple of 2^(L-lmax), so progress is guaranteed. */
    for (int pass = 0; pass < 64 && kr < one; pass++) {
        int moved = 0;
        for (int j = n - 1; j >= 0 && kr < one; j--) {
            int s = g_order[j];
            while (len[s] > 1) {
                uint64_t d = 1ULL << (L - len[s]);
                if (kr + d > one) break;
                kr += d; len[s]--; moved = 1;
            }
        }
        if (!moved) break;
    }
    return (kr == one) ? HUFF_OK : HUFF_ERR_FMT;
}
/* ═══ Canonical codes (RFC 1951 §3.2.2), stored LSB-first ═════════════ */
void huff_gen_canonical(const uint8_t *len, int n, huff_code_t *out)
{
    int cnt[HUFF_MAX_CODE_LEN + 1];
    uint32_t next[HUFF_MAX_CODE_LEN + 1];
    memset(cnt, 0, sizeof cnt);
    memset(next, 0, sizeof next);
    int mxl = 0;
    for (int i = 0; i < n; i++) if (len[i]) { cnt[len[i]]++; if (len[i] > mxl) mxl = len[i]; }
    uint32_t c = 0;
    for (int l = 1; l <= mxl; l++) { c = (c + (uint32_t)cnt[l - 1]) << 1; next[l] = c; }
    memset(out, 0, (size_t)n * sizeof *out);
    for (int s = 0; s < n; s++) {
        if (!len[s]) continue;
        uint32_t msb = next[len[s]]++;
        out[s].len  = len[s];
        out[s].bits = huff_bit_reverse(msb, len[s]);   /* stream order */
    }
}
/* ═══ Rebuild an explicit tree (bitwise decoder / cross-check) ════════ */
static uint16_t tnew(huff_tree_t *T)
{
    uint16_t k = (uint16_t)T->used++;
    T->n[k].left = T->n[k].right = HUFF_NIL;
    T->n[k].freq = 0; T->n[k].sym = 0; T->n[k].pad_ = 0;
    return k;
}
int huff_rebuild_tree(const huff_code_t *codes, int n, huff_tree_t *T)
{
    T->used = 0;
    uint16_t root = tnew(T);
    if (n == 1) {                        /* degenerate: both edges -> leaf */
        uint16_t leaf = tnew(T);
        T->n[leaf].sym = 0;
        T->n[root].left = T->n[root].right = leaf;
        T->root = root;
        return root;
    }
    for (int s = 0; s < n; s++) {
        if (!codes[s].len) continue;
        uint16_t cur = root;
        for (int i = 0; i < codes[s].len; i++) {
            int bit = (int)((codes[s].bits >> i) & 1u);
            uint16_t *slot = bit ? &T->n[cur].right : &T->n[cur].left;
            if (*slot == HUFF_NIL) *slot = tnew(T);
            cur = *slot;
        }
        T->n[cur].sym = (uint16_t)s;
    }
    T->root = root;
    return root;
}