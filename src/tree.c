/**
 * @file tree.c
 * @brief Frequencies -> code lengths -> canonical codes, plus tree rebuild.
 *
 * Pipeline order: huff_build_lengths() (heap merge) -> huff_limit_lengths()
 * (Kraft repair) -> huff_gen_canonical() (RFC 1951 codes, stored LSB-first)
 * -> huff_rebuild_tree() (explicit tree for the bitwise oracle).
 *
 * Everything runs out of file-scope scratch: no malloc, no deep recursion, and
 * deterministic tie-breaks so the encoder is reproducible (ui/tools.py asserts
 * bit-identical output across two runs).  Public API contracts live in
 * huffman.h.
 */
#include "huffman.h"

/* ═══ Static scratch (no malloc) ══════════════════════════════════════ */
static huff_tree_t g_xTree;                            /**< Node pool, ~128 KiB.        */
static uint16_t    g_usHeap[HUFF_MAX_SYMBOLS + 1];     /**< Min-heap of node indices.   */
static uint16_t    g_usDepth[2 * HUFF_MAX_SYMBOLS];    /**< Node index -> tree depth.   */
static uint16_t    g_usFreqOrder[HUFF_MAX_SYMBOLS];    /**< Symbol indices, freq-asc.   */

/* huff_tree_scratch() — see huffman.h. */
huff_tree_t *huff_tree_scratch(void) { return &g_xTree; }

/* huff_tree_static_bytes() — see huffman.h. */
size_t huff_tree_static_bytes(void)
{
    return sizeof g_xTree + sizeof g_usHeap + sizeof g_usDepth + sizeof g_usFreqOrder;
}

/* ═══ Bit reverse ═════════════════════════════════════════════════════ */

/* huff_bit_reverse() — see huffman.h. */
uint32_t huff_bit_reverse(uint32_t ulValue, int lNumBits)
{
    if (lNumBits <= 0) return 0;
    /* Standard 32-bit swap network: pairs, nibbles, bytes, halves. */
    ulValue = ((ulValue >> 1)  & 0x55555555u) | ((ulValue & 0x55555555u) << 1);
    ulValue = ((ulValue >> 2)  & 0x33333333u) | ((ulValue & 0x33333333u) << 2);
    ulValue = ((ulValue >> 4)  & 0x0F0F0F0Fu) | ((ulValue & 0x0F0F0F0Fu) << 4);
    ulValue = ((ulValue >> 8)  & 0x00FF00FFu) | ((ulValue & 0x00FF00FFu) << 8);
    ulValue = (ulValue >> 16) | (ulValue << 16);
    return ulValue >> (32 - lNumBits);      /* right-align the reversed field */
}

/* huff_ceil_log2() — see huffman.h. */
int huff_ceil_log2(int lValue)
{
    int lBits = 0;
    while ((1 << lBits) < lValue) lBits++;
    return lBits;
}

/* huff_max_code_len() — see huffman.h. */
int huff_max_code_len(const uint8_t *pucLen, int lNumSymbols)
{
    int lMax = 0;
    for (int lIdx = 0; lIdx < lNumSymbols; lIdx++)
        if (pucLen[lIdx] > lMax) lMax = pucLen[lIdx];
    return lMax;
}

/* ═══ Min-heap over node indices (deterministic tie-break) ════════════ */

/**
 * @brief Heap ordering predicate: lower frequency first, then lower index.
 * @param pxTree  Tree whose node pool supplies the frequencies.
 * @param usA     First node index to compare.
 * @param usB     Second node index to compare.
 * @return Non-zero if @p usA orders strictly before @p usB.
 * @note The index tie-break is what makes the tree — and therefore the whole
 *       .huf file — reproducible across runs.
 */
static int prvHeapLess(const huff_tree_t *pxTree, uint16_t usA, uint16_t usB)
{
    if (pxTree->xNodePool[usA].ullFreq != pxTree->xNodePool[usB].ullFreq)
        return pxTree->xNodePool[usA].ullFreq < pxTree->xNodePool[usB].ullFreq;
    return usA < usB;
}

/**
 * @brief Push node @p usNode onto g_usHeap and restore the heap property.
 * @param pxTree       Tree whose node pool backs the comparisons.
 * @param plHeapCount  [in,out] Current heap size; incremented by one.
 * @param usNode       Node index to insert.
 */
static void prvHeapPush(huff_tree_t *pxTree, int *plHeapCount, uint16_t usNode)
{
    int lIdx = (*plHeapCount)++;
    g_usHeap[lIdx] = usNode;
    while (lIdx > 0) {                                  /* sift up */
        int lParent = (lIdx - 1) / 2;
        if (!prvHeapLess(pxTree, g_usHeap[lIdx], g_usHeap[lParent])) break;
        uint16_t usTmp = g_usHeap[lParent];
        g_usHeap[lParent] = g_usHeap[lIdx];
        g_usHeap[lIdx] = usTmp;
        lIdx = lParent;
    }
}

/**
 * @brief Pop the minimum node index from g_usHeap.
 * @param pxTree       Tree whose node pool backs the comparisons.
 * @param plHeapCount  [in,out] Current heap size; decremented by one.
 * @return The node index that ordered first.
 */
static uint16_t prvHeapPop(huff_tree_t *pxTree, int *plHeapCount)
{
    uint16_t usTop = g_usHeap[0];
    g_usHeap[0] = g_usHeap[--(*plHeapCount)];
    int lIdx = 0;
    for (;;) {                                          /* sift down */
        int lMin = lIdx, lLeft = 2 * lIdx + 1, lRight = 2 * lIdx + 2;
        if (lLeft  < *plHeapCount && prvHeapLess(pxTree, g_usHeap[lLeft],  g_usHeap[lMin])) lMin = lLeft;
        if (lRight < *plHeapCount && prvHeapLess(pxTree, g_usHeap[lRight], g_usHeap[lMin])) lMin = lRight;
        if (lMin == lIdx) break;
        uint16_t usTmp = g_usHeap[lMin];
        g_usHeap[lMin] = g_usHeap[lIdx];
        g_usHeap[lIdx] = usTmp;
        lIdx = lMin;
    }
    return usTop;
}

/* ═══ Code lengths ════════════════════════════════════════════════════ */

/* huff_build_lengths() — see huffman.h.
 *
 * Implementation note: depth is computed TOP-DOWN over creation order.  Every
 * parent is created after both of its children, so parent index > child index
 * and a single reverse scan suffices.  (The original recursive DFS could
 * recurse 4095 deep on an adversarial alphabet.) */
int huff_build_lengths(const uint64_t *pullFreq, int lNumSymbols, uint8_t *pucLen, int lLimit)
{
    if (lNumSymbols <= 0) return HUFF_OK;
    if (lNumSymbols == 1) { pucLen[0] = 1; return HUFF_OK; }  /* degenerate 1-bit code */
    if (lNumSymbols > HUFF_MAX_SYMBOLS) return HUFF_ERR_ALPHA;

    huff_tree_t *pxTree = &g_xTree;
    pxTree->lNodesUsed = 0;

    /* Leaves occupy indices 0..lNumSymbols-1, i.e. leaf index == symbol index. */
    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        huff_node_t *pxNode = &pxTree->xNodePool[pxTree->lNodesUsed++];
        pxNode->ullFreq       = pullFreq[lSym];
        pxNode->usLeftChild   = HUFF_NIL;
        pxNode->usRightChild  = HUFF_NIL;
        pxNode->usSymbolIndex = (uint16_t)lSym;
        pxNode->usPadding     = 0;
    }

    int lHeapCount = 0;
    for (int lSym = 0; lSym < lNumSymbols; lSym++)
        prvHeapPush(pxTree, &lHeapCount, (uint16_t)lSym);

    /* Classic Huffman merge: combine the two cheapest subtrees until one remains. */
    while (lHeapCount > 1) {
        uint16_t usLeft   = prvHeapPop(pxTree, &lHeapCount);
        uint16_t usRight  = prvHeapPop(pxTree, &lHeapCount);
        uint16_t usParent = (uint16_t)pxTree->lNodesUsed++;
        pxTree->xNodePool[usParent].ullFreq = pxTree->xNodePool[usLeft].ullFreq +
                                              pxTree->xNodePool[usRight].ullFreq;
        pxTree->xNodePool[usParent].usLeftChild   = usLeft;
        pxTree->xNodePool[usParent].usRightChild  = usRight;
        pxTree->xNodePool[usParent].usSymbolIndex = 0;
        pxTree->xNodePool[usParent].usPadding     = 0;
        prvHeapPush(pxTree, &lHeapCount, usParent);
    }
    pxTree->lRootIndex = (int)prvHeapPop(pxTree, &lHeapCount);   /* == lNodesUsed - 1 */

    /* Single reverse scan: parents precede their children in this order. */
    g_usDepth[pxTree->lRootIndex] = 0;
    for (int lNode = pxTree->lNodesUsed - 1; lNode >= 0; lNode--) {
        if (pxTree->xNodePool[lNode].usLeftChild == HUFF_NIL) continue;       /* leaf */
        g_usDepth[pxTree->xNodePool[lNode].usLeftChild]  = (uint16_t)(g_usDepth[lNode] + 1);
        g_usDepth[pxTree->xNodePool[lNode].usRightChild] = (uint16_t)(g_usDepth[lNode] + 1);
    }

    /* Saturate at 255 so pucLen stays uint8; the limiter clamps to lLimit next. */
    for (int lSym = 0; lSym < lNumSymbols; lSym++)
        pucLen[lSym] = g_usDepth[lSym] > 255 ? 255 : (uint8_t)g_usDepth[lSym];

    if (lLimit <= 0 || lLimit > HUFF_MAX_CODE_LEN) lLimit = HUFF_MAX_CODE_LEN;
    return huff_limit_lengths(pucLen, pullFreq, lNumSymbols, lLimit);
}

/* ═══ Length limiting — Kraft repair ══════════════════════════════════ */

/**
 * @brief Sort symbol indices into g_usFreqOrder, ascending by (freq, index).
 * @param pullFreq     Frequency per dense symbol index (the sort key).
 * @param lNumSymbols  Number of indices to sort.
 * @note In-place heapsort over static storage: no qsort, no comparator call,
 *       no hidden malloc; the index tie-break keeps the result deterministic.
 */
static void prvSortIndicesByFreq(const uint64_t *pullFreq, int lNumSymbols)
{
    for (int lIdx = 0; lIdx < lNumSymbols; lIdx++)
        g_usFreqOrder[lIdx] = (uint16_t)lIdx;

    /* Max-heap on (freq, index), then pop to the tail => ascending order. */
    #define KEY_LT(a,b) (pullFreq[a] != pullFreq[b] ? pullFreq[a] < pullFreq[b] : (a) < (b))

    for (int lStart = lNumSymbols / 2 - 1; lStart >= 0; lStart--) {
        int lIdx = lStart;
        for (;;) {                                      /* sift down */
            int lLeft = 2 * lIdx + 1, lRight = lLeft + 1, lMax = lIdx;
            if (lLeft  < lNumSymbols && KEY_LT(g_usFreqOrder[lMax], g_usFreqOrder[lLeft]))  lMax = lLeft;
            if (lRight < lNumSymbols && KEY_LT(g_usFreqOrder[lMax], g_usFreqOrder[lRight])) lMax = lRight;
            if (lMax == lIdx) {
                break;
            }
            uint16_t usTmp = g_usFreqOrder[lMax];
            g_usFreqOrder[lMax] = g_usFreqOrder[lIdx];
            g_usFreqOrder[lIdx] = usTmp;
            lIdx = lMax;
        }
    }
    for (int lEnd = lNumSymbols - 1; lEnd > 0; lEnd--) {
        uint16_t usTmp = g_usFreqOrder[0];
        g_usFreqOrder[0]    = g_usFreqOrder[lEnd];
        g_usFreqOrder[lEnd] = usTmp;
        int lIdx = 0;
        for (;;) {                                      /* sift down */
            int lLeft = 2 * lIdx + 1, lRight = lLeft + 1, lMax = lIdx;
            if (lLeft  < lEnd && KEY_LT(g_usFreqOrder[lMax], g_usFreqOrder[lLeft]))  lMax = lLeft;
            if (lRight < lEnd && KEY_LT(g_usFreqOrder[lMax], g_usFreqOrder[lRight])) lMax = lRight;
            if (lMax == lIdx) {
                break;
            }
            uint16_t usTmp2 = g_usFreqOrder[lMax];
            g_usFreqOrder[lMax] = g_usFreqOrder[lIdx];
            g_usFreqOrder[lIdx] = usTmp2;
            lIdx = lMax;
        }
    }
    #undef KEY_LT
}

/* huff_limit_lengths() — see huffman.h. */
int huff_limit_lengths(uint8_t *pucLen, const uint64_t *pullFreq, int lNumSymbols, int lLimit)
{
    if (lNumSymbols <= 1) {
        if (lNumSymbols == 1) pucLen[0] = 1;
        return HUFF_OK;
    }

    /* A complete code over n symbols needs at least ceil(log2 n) bits. */
    int lMinLen = huff_ceil_log2(lNumSymbols);
    if (lLimit < lMinLen)           lLimit = lMinLen;
    if (lLimit > HUFF_MAX_CODE_LEN) lLimit = HUFF_MAX_CODE_LEN;

    for (int lSym = 0; lSym < lNumSymbols; lSym++)
        if (pucLen[lSym] > lLimit) pucLen[lSym] = (uint8_t)lLimit;

    /* Kraft sum scaled by 2^L so it stays integral. */
    uint64_t ullBudget = 1ULL << lLimit, ullKraft = 0;
    for (int lSym = 0; lSym < lNumSymbols; lSym++)
        ullKraft += 1ULL << (lLimit - pucLen[lSym]);
    if (ullKraft == ullBudget) return HUFF_OK;              /* clamping was free */

    prvSortIndicesByFreq(pullFreq, lNumSymbols);

    /* Over budget: lengthen the cheapest symbols (each +1 bit halves its cost). */
    for (int lRank = 0; lRank < lNumSymbols && ullKraft > ullBudget; ) {
        int lSym = g_usFreqOrder[lRank];
        if (pucLen[lSym] >= lLimit) {                       /* already maximal */
            lRank++;
            continue;
        }
        ullKraft -= 1ULL << (lLimit - pucLen[lSym] - 1);
        pucLen[lSym]++;
    }

    /* Under budget: reclaim slack for the most valuable symbols that still fit.
     * Slack is always a multiple of 2^(L-lmax), so progress is guaranteed; the
     * pass cap is belt-and-braces against a pathological input. */
    for (int lPass = 0; lPass < 64 && ullKraft < ullBudget; lPass++) {
        int bMoved = 0;
        for (int lRank = lNumSymbols - 1; lRank >= 0 && ullKraft < ullBudget; lRank--) {
            int lSym = g_usFreqOrder[lRank];
            while (pucLen[lSym] > 1) {
                uint64_t ullDelta = 1ULL << (lLimit - pucLen[lSym]);
                if (ullKraft + ullDelta > ullBudget) break;
                ullKraft += ullDelta;
                pucLen[lSym]--;
                bMoved = 1;
            }
        }
        if (!bMoved) break;
    }

    return (ullKraft == ullBudget) ? HUFF_OK : HUFF_ERR_FMT;
}

/* ═══ Canonical codes (RFC 1951 §3.2.2), stored LSB-first ═════════════ */

/* huff_gen_canonical() — see huffman.h. */
void huff_gen_canonical(const uint8_t *pucLen, int lNumSymbols, huff_code_t *pxOut)
{
    int      lCountPerLen[HUFF_MAX_CODE_LEN + 1];   /* symbols of each length          */
    uint32_t ulNextCode  [HUFF_MAX_CODE_LEN + 1];   /* next MSB-first code per length  */
    memset(lCountPerLen, 0, sizeof lCountPerLen);
    memset(ulNextCode,   0, sizeof ulNextCode);

    int lMaxLen = 0;
    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        if (!pucLen[lSym]) continue;
        lCountPerLen[pucLen[lSym]]++;
        if (pucLen[lSym] > lMaxLen) lMaxLen = pucLen[lSym];
    }

    /* First code of length l = (first code of l-1 + count of l-1) << 1. */
    uint32_t ulCode = 0;
    for (int lLen = 1; lLen <= lMaxLen; lLen++) {
        ulCode = (ulCode + (uint32_t)lCountPerLen[lLen - 1]) << 1;
        ulNextCode[lLen] = ulCode;
    }

    memset(pxOut, 0, (size_t)lNumSymbols * sizeof *pxOut);
    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        if (!pucLen[lSym]) continue;
        uint32_t ulMsbFirst = ulNextCode[pucLen[lSym]]++;
        pxOut[lSym].ucLength = pucLen[lSym];
        pxOut[lSym].ulBits   = huff_bit_reverse(ulMsbFirst, pucLen[lSym]);   /* stream order */
    }
}

/* ═══ Rebuild an explicit tree (bitwise decoder / cross-check) ════════ */

/**
 * @brief Bump-allocate one empty node from @p pxTree's pool.
 * @param pxTree  Tree whose pool is extended; huff_tree_t::lNodesUsed is
 *                incremented.
 * @return Index of the freshly initialised node (children = HUFF_NIL).
 */
static uint16_t prvTreeNewNode(huff_tree_t *pxTree)
{
    uint16_t usNode = (uint16_t)pxTree->lNodesUsed++;
    pxTree->xNodePool[usNode].usLeftChild   = HUFF_NIL;
    pxTree->xNodePool[usNode].usRightChild  = HUFF_NIL;
    pxTree->xNodePool[usNode].ullFreq       = 0;
    pxTree->xNodePool[usNode].usSymbolIndex = 0;
    pxTree->xNodePool[usNode].usPadding     = 0;
    return usNode;
}

/* huff_rebuild_tree() — see huffman.h. */
int huff_rebuild_tree(const huff_code_t *pxCodes, int lNumSymbols, huff_tree_t *pxTree)
{
    pxTree->lNodesUsed = 0;
    uint16_t usRoot = prvTreeNewNode(pxTree);

    if (lNumSymbols == 1) {              /* degenerate: both edges -> the leaf */
        uint16_t usLeaf = prvTreeNewNode(pxTree);
        pxTree->xNodePool[usLeaf].usSymbolIndex = 0;
        pxTree->xNodePool[usRoot].usLeftChild  = usLeaf;
        pxTree->xNodePool[usRoot].usRightChild = usLeaf;
        pxTree->lRootIndex = usRoot;
        return usRoot;
    }

    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        if (!pxCodes[lSym].ucLength) continue;
        uint16_t usCur = usRoot;
        for (int lBitIdx = 0; lBitIdx < pxCodes[lSym].ucLength; lBitIdx++) {
            int lBit = (int)((pxCodes[lSym].ulBits >> lBitIdx) & 1u);   /* stream order */
            uint16_t *pusSlot = lBit ? &pxTree->xNodePool[usCur].usRightChild
                                     : &pxTree->xNodePool[usCur].usLeftChild;
            if (*pusSlot == HUFF_NIL) *pusSlot = prvTreeNewNode(pxTree);
            usCur = *pusSlot;
        }
        pxTree->xNodePool[usCur].usSymbolIndex = (uint16_t)lSym;
    }

    pxTree->lRootIndex = usRoot;
    return usRoot;
}