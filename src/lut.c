/**
 * @file lut.c
 * @brief Decode tables: primary LUT, extension sub-tables, canonical slow path.
 *
 * Nothing here calls malloc; everything lives in `.bss`.
 *
 *   xPrimary[1<<hw]       : direct symbol | EXT pointer | SLOW marker
 *   xExt[HUFF_EXT_ENTRIES]: bump-allocated arena of sub-tables
 *   canonical tables      : the shared fallback for sparse prefixes AND the
 *                           overflow valve when the arena is full — which is
 *                           what makes the builder infallible.
 *
 * Primary entry encoding for EXT:
 *     usValue  = absolute arena offset (arena <= 65536 => fits uint16)
 *     ucLength = sub-table width w_p  (the consumed width is always hw)
 * => the hot path does two loads and zero pointer chases.
 *
 * Public API contracts live in huffman.h.
 */
#include "huffman.h"

static huff_lut_t g_xLut;                            /**< The table set, ~300 KiB .bss. */

/* Build-time survey of the long codes, indexed by primary prefix. */
static uint8_t  g_ucSuffixBits[HUFF_PRIMARY_MAX];    /**< Longest suffix (len-hw) per prefix. */
static uint16_t g_usPrefixSymCount[HUFF_PRIMARY_MAX];/**< Long symbols sharing that prefix.   */

/* huff_lut_instance() — see huffman.h. */
huff_lut_t *huff_lut_instance(void) { return &g_xLut; }

/* huff_lut_static_bytes() — see huffman.h. */
size_t huff_lut_static_bytes(void)
{
    return sizeof g_xLut + sizeof g_ucSuffixBits + sizeof g_usPrefixSymCount;
}

/* ── Canonical (Moffat–Turpin) tables ─────────────────────────────────── */

/* huff_canon_init() — see huffman.h. */
void huff_canon_init(huff_lut_t *pxLut, const uint8_t *pucLen, int lNumSymbols)
{
    memset(pxLut->lCount, 0, sizeof pxLut->lCount);

    int lMaxLen = 0;
    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        pxLut->lCount[pucLen[lSym]]++;
        if (pucLen[lSym] > lMaxLen) lMaxLen = pucLen[lSym];
    }
    pxLut->lMaxLen = lMaxLen ? lMaxLen : 1;     /* never peek 0 bits */

    /* lFirstCode[l] / lFirstIndex[l]: the MSB-first code and sorted-array slot
     * where length-l codes begin. */
    int32_t lCode = 0, lIndex = 0;
    for (int lLen = 1; lLen <= pxLut->lMaxLen; lLen++) {
        pxLut->lFirstCode[lLen]  = lCode;
        pxLut->lFirstIndex[lLen] = lIndex;
        lCode   = (lCode + pxLut->lCount[lLen]) << 1;
        lIndex += pxLut->lCount[lLen];
    }

    int lSlot = 0;
    for (int lLen = 1; lLen <= pxLut->lMaxLen; lLen++)
        for (int lSym = 0; lSym < lNumSymbols; lSym++)
            if (pucLen[lSym] == lLen) pxLut->usSortedSymbols[lSlot++] = (uint16_t)lSym;
}

/* huff_canon_decode() — see huffman.h.
 *
 * Implementation note: the stream is LSB-first but canonical comparison needs
 * MSB-first, so the whole lMaxLen-bit window is reversed ONCE.  The first l
 * stream bits, MSB-first, are then just  ulReversed >> (lMaxLen - l). */
int huff_canon_decode(const huff_lut_t *pxLut, huff_bs_t *pxBs)
{
    uint32_t ulWindow   = (uint32_t)huff_bs_peek(pxBs, pxLut->lMaxLen);
    uint32_t ulReversed = huff_bit_reverse(ulWindow, pxLut->lMaxLen);

    for (int lLen = 1; lLen <= pxLut->lMaxLen; lLen++) {
        int32_t lCandidate = (int32_t)(ulReversed >> (pxLut->lMaxLen - lLen));
        int32_t lOffset    = lCandidate - pxLut->lFirstCode[lLen];
        if (lOffset >= 0 && lOffset < pxLut->lCount[lLen]) {     /* length found */
            huff_bs_skip(pxBs, lLen);
            return pxLut->usSortedSymbols[pxLut->lFirstIndex[lLen] + lOffset];
        }
    }

    huff_bs_skip(pxBs, 1);       /* corrupt stream: still make progress */
    return -1;
}

/* ── Builder ──────────────────────────────────────────────────────────── */

/* huff_lut_build() — see huffman.h. */
int huff_lut_build(huff_lut_t *pxLut, const uint8_t *pucLen, const huff_code_t *pxCodes,
                   int lNumSymbols, int lHWidth, int bForceCanon)
{
    huff_canon_init(pxLut, pucLen, lNumSymbols);     /* the fallback must always exist */
    pxLut->lNumSymbols = lNumSymbols;
    pxLut->ulNumExtTables = pxLut->ulNumSlowPrefixes = pxLut->ulExtEntriesUsed = 0;
    pxLut->dProbExt = pxLut->dProbSlow = 0.0;

    /* ── Degenerate alphabet: one symbol, one bit, both slots ───────────── */
    if (lNumSymbols <= 1) {
        pxLut->lHWidth = 1;
        pxLut->eStrategy = HUFF_S_FLAT;
        pxLut->xPrimary[0].usValue  = 0;
        pxLut->xPrimary[0].ucLength = 1;
        pxLut->xPrimary[0].ucFlags  = 0;
        pxLut->xPrimary[1] = pxLut->xPrimary[0];
        pxLut->szLiveBytes = 2 * sizeof(huff_lut_entry_t);
        return HUFF_OK;
    }

    /* ── Forced canonical: a 1-bit primary whose both slots say SLOW ────── */
    if (bForceCanon) {
        pxLut->lHWidth = 1;
        pxLut->eStrategy = HUFF_S_CANON;
        pxLut->xPrimary[0].usValue  = pxLut->xPrimary[1].usValue  = 0;
        pxLut->xPrimary[0].ucLength = pxLut->xPrimary[1].ucLength = 0;   /* consume nothing */
        pxLut->xPrimary[0].ucFlags  = pxLut->xPrimary[1].ucFlags  = HUFF_LUT_SLOW;
        pxLut->ulNumSlowPrefixes = 2;
        pxLut->dProbSlow = 1.0;
        pxLut->szLiveBytes = sizeof pxLut->usSortedSymbols[0] * (size_t)lNumSymbols;
        return HUFF_OK;
    }

    if (lHWidth < HUFF_MIN_HWIDTH) lHWidth = HUFF_MIN_HWIDTH;
    if (lHWidth > HUFF_MAX_HWIDTH) lHWidth = HUFF_MAX_HWIDTH;
    if (lHWidth > pxLut->lMaxLen)  lHWidth = pxLut->lMaxLen;   /* no point in padding */
    pxLut->lHWidth = lHWidth;

    const uint32_t ulPrimarySize = 1u << lHWidth;
    memset(g_ucSuffixBits, 0, ulPrimarySize);
    memset(g_usPrefixSymCount, 0, ulPrimarySize * sizeof g_usPrefixSymCount[0]);

    /* ── Survey the long codes: per prefix, how wide and how many? ──────── */
    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        if (pxCodes[lSym].ucLength <= (uint8_t)lHWidth) continue;
        /* Stream order => the FIRST hw bits are the LOW hw bits of ulBits. */
        uint32_t ulPrefix    = pxCodes[lSym].ulBits & (ulPrimarySize - 1);
        uint8_t  ucSuffixLen = (uint8_t)(pxCodes[lSym].ucLength - lHWidth);
        if (ucSuffixLen > g_ucSuffixBits[ulPrefix]) g_ucSuffixBits[ulPrefix] = ucSuffixLen;
        g_usPrefixSymCount[ulPrefix]++;
    }

    /* ── Default every slot to SLOW ─────────────────────────────────────
     *  This is also the safe resting state for an incomplete code: an
     *  unreachable prefix decodes through the canonical path, which reports
     *  corruption instead of inventing a symbol. */
    for (uint32_t ulSlot = 0; ulSlot < ulPrimarySize; ulSlot++) {
        pxLut->xPrimary[ulSlot].usValue  = 0;
        pxLut->xPrimary[ulSlot].ucLength = 0;
        pxLut->xPrimary[ulSlot].ucFlags  = HUFF_LUT_SLOW;
    }

    /* ── Short codes: replicate across every slot sharing the prefix ────── */
    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        if (pxCodes[lSym].ucLength > (uint8_t)lHWidth) continue;
        uint32_t ulCode     = pxCodes[lSym].ulBits;
        uint32_t ulReplicas = 1u << (lHWidth - pxCodes[lSym].ucLength);   /* "don't care" bits */
        for (uint32_t ulRep = 0; ulRep < ulReplicas; ulRep++) {
            huff_lut_entry_t *pxEntry = &pxLut->xPrimary[ulCode | (ulRep << pxCodes[lSym].ucLength)];
            pxEntry->usValue  = (uint16_t)lSym;
            pxEntry->ucLength = pxCodes[lSym].ucLength;
            pxEntry->ucFlags  = 0;                                        /* direct hit */
        }
    }

    /* ── Sub-tables: dynamic width, replication cap, arena cap -> else SLOW
     *  A sub-table is worth it only if it is small (<= HUFF_EXT_MAX_SLOTS),
     *  not mostly padding (<= HUFF_EXT_MAX_REPL replication) and the arena
     *  still has room.  Anything else costs more cache than it saves. */
    for (uint32_t ulPrefix = 0; ulPrefix < ulPrimarySize; ulPrefix++) {
        if (!g_ucSuffixBits[ulPrefix]) continue;                 /* no long codes here */
        uint32_t ulSubWidth = g_ucSuffixBits[ulPrefix], ulSubSlots = 1u << ulSubWidth;
        int bFits = (ulSubSlots <= HUFF_EXT_MAX_SLOTS) &&
                    (ulSubSlots <= (uint32_t)g_usPrefixSymCount[ulPrefix] * HUFF_EXT_MAX_REPL) &&
                    (pxLut->ulExtEntriesUsed + ulSubSlots <= HUFF_EXT_ENTRIES);
        if (bFits) {
            pxLut->xPrimary[ulPrefix].usValue  = (uint16_t)pxLut->ulExtEntriesUsed;
            pxLut->xPrimary[ulPrefix].ucLength = (uint8_t)ulSubWidth;
            pxLut->xPrimary[ulPrefix].ucFlags  = HUFF_LUT_EXT;
            pxLut->ulExtEntriesUsed += ulSubSlots;               /* bump-allocate */
            pxLut->ulNumExtTables++;
        } else {
            pxLut->xPrimary[ulPrefix].ucFlags = HUFF_LUT_SLOW;
            pxLut->ulNumSlowPrefixes++;
        }
    }

    /* ── Fill the sub-tables that were granted arena space ──────────────── */
    for (int lSym = 0; lSym < lNumSymbols; lSym++) {
        if (pxCodes[lSym].ucLength <= (uint8_t)lHWidth) continue;
        uint32_t ulPrefix = pxCodes[lSym].ulBits & (ulPrimarySize - 1);
        huff_lut_entry_t *pxPrimaryEntry = &pxLut->xPrimary[ulPrefix];
        if (!(pxPrimaryEntry->ucFlags & HUFF_LUT_EXT)) continue;  /* routed to SLOW */

        uint32_t ulExtBase   = pxPrimaryEntry->usValue;
        uint32_t ulSubWidth  = pxPrimaryEntry->ucLength;
        uint32_t ulSuffix    = pxCodes[lSym].ulBits >> lHWidth;   /* bits after the prefix */
        uint32_t ulSuffixLen = (uint32_t)pxCodes[lSym].ucLength - (uint32_t)lHWidth;
        uint32_t ulReplicas  = 1u << (ulSubWidth - ulSuffixLen);
        for (uint32_t ulRep = 0; ulRep < ulReplicas; ulRep++) {
            huff_lut_entry_t *pxEntry = &pxLut->xExt[ulExtBase + (ulSuffix | (ulRep << ulSuffixLen))];
            pxEntry->usValue  = (uint16_t)lSym;
            pxEntry->ucLength = (uint8_t)ulSuffixLen;            /* consumed after hw */
            pxEntry->ucFlags  = 0;
        }
    }

    /* Kraft-weighted probabilities: each primary slot owns 2^-hw of the code
     * space, so these are exact for an ideal (complete) code. */
    pxLut->dProbExt    = (double)pxLut->ulNumExtTables    / (double)ulPrimarySize;
    pxLut->dProbSlow   = (double)pxLut->ulNumSlowPrefixes / (double)ulPrimarySize;
    pxLut->szLiveBytes = (size_t)(ulPrimarySize + pxLut->ulExtEntriesUsed) * sizeof(huff_lut_entry_t);
    pxLut->eStrategy   = (pxLut->ulNumExtTables || pxLut->ulNumSlowPrefixes) ? HUFF_S_EXT : HUFF_S_FLAT;
    return HUFF_OK;
}