/**
 * @file encode.c
 * @brief Two-pass order-0 encoder: histogram, alphabet choice, header, bits.
 *
 * Pass 1 counts bytes and (unless `--alphabet byte`) code points; the
 * code-point histogram uses a direct ASCII lane plus an open-addressed hash
 * table (linear probing — see HUFF_HASH_SIZE in huffman.h).  Both alphabets
 * are then costed exactly (real header size + order-0 entropy) and the cheaper
 * one wins.  Pass 2 re-reads the input and emits codes.
 *
 * All scratch is file-scope static: no malloc except the I/O window.
 * The input is read twice (`rewind`), so it must be seekable.
 * Public API contracts live in huffman.h.
 */
#include "huffman.h"
#include <math.h>

/* ── LE writers ───────────────────────────────────────────────────────── */

/**
 * @brief Write one byte to @p pxFile.
 * @param pxFile   Destination stream.
 * @param ucValue  Byte to write.
 * @return 0 on success, -1 on write failure.
 */
static int prvWriteU8(FILE *pxFile, uint8_t ucValue)
{
    return fputc(ucValue, pxFile) == EOF ? -1 : 0;
}

/**
 * @brief Write a little-endian uint16 to @p pxFile.
 * @param pxFile   Destination stream.
 * @param usValue  Value to write (host order in, LE on the wire).
 * @return 0 on success, -1 on write failure.
 */
static int prvWriteU16(FILE *pxFile, uint16_t usValue)
{
    uint8_t ucBuf[2] = { (uint8_t)usValue, (uint8_t)(usValue >> 8) };
    return fwrite(ucBuf, 1, 2, pxFile) == 2 ? 0 : -1;
}

/**
 * @brief Write a little-endian uint32 to @p pxFile.
 * @param pxFile   Destination stream.
 * @param ulValue  Value to write (host order in, LE on the wire).
 * @return 0 on success, -1 on write failure.
 */
static int prvWriteU32(FILE *pxFile, uint32_t ulValue)
{
    uint8_t ucBuf[4];
    for (int lIdx = 0; lIdx < 4; lIdx++) ucBuf[lIdx] = (uint8_t)(ulValue >> (lIdx * 8));
    return fwrite(ucBuf, 1, 4, pxFile) == 4 ? 0 : -1;
}

/**
 * @brief Write a little-endian uint64 to @p pxFile.
 * @param pxFile    Destination stream.
 * @param ullValue  Value to write (host order in, LE on the wire).
 * @return 0 on success, -1 on write failure.
 */
static int prvWriteU64(FILE *pxFile, uint64_t ullValue)
{
    uint8_t ucBuf[8];
    for (int lIdx = 0; lIdx < 8; lIdx++) ucBuf[lIdx] = (uint8_t)(ullValue >> (lIdx * 8));
    return fwrite(ucBuf, 1, 8, pxFile) == 8 ? 0 : -1;
}

/**
 * @brief Write @p ulValue as a LEB128-style varint (7 payload bits per byte,
 *        high bit = continuation).
 * @param pxFile   Destination stream.
 * @param ulValue  Value to encode; 1..5 bytes on the wire.
 * @return 0 on success, -1 on write failure.
 * @note Mirrors prvReadVarint() in decode.c and prvVarintLen() below —
 *       all three must agree byte for byte.
 */
static int prvWriteVarint(FILE *pxFile, uint32_t ulValue)
{
    while (ulValue >= HUFF_VARINT_CONT_FLAG) {
        if (prvWriteU8(pxFile, (uint8_t)((ulValue & HUFF_VARINT_PAYLOAD_MASK) | HUFF_VARINT_CONT_FLAG)))
            return -1;
        ulValue >>= HUFF_VARINT_PAYLOAD_BITS;
    }
    return prvWriteU8(pxFile, (uint8_t)ulValue);
}

/**
 * @brief Encoded size of @p ulValue as a varint, without encoding it.
 * @param ulValue  Value that would be encoded.
 * @return Length in bytes, 1..HUFF_VARINT_MAX_BYTES.
 * @note Must agree with prvWriteVarint() exactly: prvHeaderBytesEstimate()
 *       feeds the *stored* decision, which is advertised as exact.
 */
static int prvVarintLen(uint32_t ulValue)
{
    int lBytes = 1;
    while (ulValue >= HUFF_VARINT_CONT_FLAG) {
        ulValue >>= HUFF_VARINT_PAYLOAD_BITS;
        lBytes++;
    }
    return lBytes;
}

/* huff_strategy_name() — see huffman.h. */
const char *huff_strategy_name(int eStrategy)
{
    static const char *pcNames[] = { "flat", "ext", "canon" };
    return (eStrategy >= 0 && eStrategy <= 2) ? pcNames[eStrategy] : "?";
}

/* ── Static symbol table (dense remap) ────────────────────────────────── */

/** @brief Empty-slot sentinel for the code-point hash table (0xFFFFFFFF is not a code point). */
#define ST_EMPTY 0xFFFFFFFFu

/** @brief Cost model for the hwidth search: per primary slot fill cost. */
#define HUFF_COST_FILL_PER_SLOT 4.0
/** @brief Cost model: extra cost per symbol that needs the extension path. */
#define HUFF_COST_EXT_PENALTY   3.0
/** @brief Cost model: per-symbol cost of the table-free canonical decoder. */
#define HUFF_COST_CANON_PER_SYM 8.0

/* ASCII fast lane: code points < 128 skip hashing entirely. */
static uint64_t g_ullAsciiCount[HUFF_ASCII_LIMIT];  /**< ASCII code point -> frequency.    */
static uint16_t g_usAsciiIndex[HUFF_ASCII_LIMIT];   /**< ASCII code point -> dense index.  */

/* Open-addressed (linear probing) table for code points >= 128. */
static uint32_t g_ulHashKey  [HUFF_HASH_SIZE];      /**< Slot -> code point, or ST_EMPTY.  */
static uint64_t g_ullHashCount[HUFF_HASH_SIZE];     /**< Slot -> frequency.                */
static uint16_t g_usHashIndex[HUFF_HASH_SIZE];      /**< Slot -> dense index (pass 2).     */

/* The materialised dense alphabet, sorted by code point. */
static uint32_t g_ulSymCodePoint[HUFF_MAX_SYMBOLS]; /**< Dense index -> code point/byte.   */
static uint64_t g_ullSymFreq    [HUFF_MAX_SYMBOLS]; /**< Dense index -> frequency.         */

/* Byte alphabet (always counted: it is the fallback and the cost baseline). */
static uint64_t g_ullByteCount[256];                /**< Byte value -> frequency.          */
static uint16_t g_usByteIndex [256];                /**< Byte value -> dense index.        */

static uint8_t     g_ucCodeLen[HUFF_MAX_SYMBOLS];   /**< Dense index -> code length.       */
static huff_code_t g_xCodes   [HUFF_MAX_SYMBOLS];   /**< Dense index -> canonical code.    */

/**
 * @brief Distinct code points seen so far — **overflow detection only**.
 * @warning This is *not* the length of g_ulSymCodePoint[]/g_ullSymFreq[].
 *          Conflating the two is what let a never-materialised (all-zero)
 *          table through to the encoder.
 */
static int g_lDistinctCodePoints;
/** @brief Sticky flag: more than HUFF_MAX_SYMBOLS distinct code points seen. */
static int g_bAlphabetOverflow;

/**
 * @brief Avalanche mix (lowbias32) applied before masking to a hash slot.
 * @param ulValue  Key to mix (a code point).
 * @return Mixed value with high entropy in the low bits.
 * @note The previous hash hardcoded `>> (32 - 13)`, i.e. a 13-bit result: at
 *       SYMS=16384 the table has 32768 slots and half of them were
 *       unreachable, silently doubling the load factor.  Mixing first makes
 *       masking the **low** bits correct at any power-of-two size.
 */
static inline uint32_t prvMix32(uint32_t ulValue)
{
    ulValue ^= ulValue >> 16; ulValue *= 0x7feb352du;
    ulValue ^= ulValue >> 15; ulValue *= 0x846ca68bu;
    ulValue ^= ulValue >> 16;
    return ulValue;
}

/**
 * @brief Home slot of @p ulCodePoint in the hash table.
 * @param ulCodePoint  Key to locate.
 * @return Slot index in [0, HUFF_HASH_SIZE); collisions probe linearly from
 *         here (see HUFF_HASH_SIZE in huffman.h).
 */
static inline size_t prvHashSlot(uint32_t ulCodePoint)
{
    return (size_t)(prvMix32(ulCodePoint) & (HUFF_HASH_SIZE - 1));
}

/**
 * @brief Clear every histogram, index map and overflow flag for a new run.
 */
static void prvSymTableReset(void)
{
    memset(g_ullAsciiCount, 0, sizeof g_ullAsciiCount);
    memset(g_usAsciiIndex,  0, sizeof g_usAsciiIndex);
    memset(g_ullHashCount,  0, sizeof g_ullHashCount);
    memset(g_usHashIndex,   0, sizeof g_usHashIndex);
    memset(g_ullByteCount,  0, sizeof g_ullByteCount);
    memset(g_ulSymCodePoint,0, sizeof g_ulSymCodePoint);
    memset(g_ullSymFreq,    0, sizeof g_ullSymFreq);
    for (int lSlot = 0; lSlot < HUFF_HASH_SIZE; lSlot++) g_ulHashKey[lSlot] = ST_EMPTY;
    g_lDistinctCodePoints = 0;
    g_bAlphabetOverflow   = 0;
}

/**
 * @brief Count one occurrence of @p ulCodePoint in the pass-1 histograms.
 * @param ulCodePoint  Symbol to count: an ASCII/Unicode scalar or a
 *                     HUFF_CP_ESCAPE pseudo code point.
 * @note Past HUFF_MAX_SYMBOLS distinct code points the counter saturates and
 *       g_bAlphabetOverflow latches: counting continues (cheaply) so pass 1
 *       need not branch out, and the decision logic reacts afterwards.
 */
static inline void prvSymTableBump(uint32_t ulCodePoint)
{
    if (ulCodePoint < HUFF_ASCII_LIMIT) {                       /* fast lane */
        if (!g_ullAsciiCount[ulCodePoint]++) {                  /* first sighting */
            if (++g_lDistinctCodePoints > HUFF_MAX_SYMBOLS) g_bAlphabetOverflow = 1;
        }
        return;
    }

    size_t szSlot = prvHashSlot(ulCodePoint);
    for (;;) {
        if (g_ulHashKey[szSlot] == ulCodePoint) {               /* existing key */
            g_ullHashCount[szSlot]++;
            return;
        }
        if (g_ulHashKey[szSlot] == ST_EMPTY) {                  /* insert */
            if (++g_lDistinctCodePoints > HUFF_MAX_SYMBOLS) {
                g_bAlphabetOverflow = 1;
                g_lDistinctCodePoints = HUFF_MAX_SYMBOLS;
                return;                                         /* refuse the insert */
            }
            g_ulHashKey[szSlot]   = ulCodePoint;
            g_ullHashCount[szSlot] = 1;
            return;
        }
        szSlot = (szSlot + 1) & (HUFF_HASH_SIZE - 1);           /* linear probe */
    }
}

/**
 * @brief Dense index of @p ulCodePoint (pass-2 lookup).
 * @param ulCodePoint  Symbol to look up.
 * @return The dense alphabet index assigned when the table was materialised.
 * @note Precondition: the code point was counted in pass 1 and the index maps
 *       were filled, so the linear probe always terminates on a hit (keys are
 *       never deleted).
 */
static inline int prvSymTableFind(uint32_t ulCodePoint)
{
    if (ulCodePoint < HUFF_ASCII_LIMIT) return g_usAsciiIndex[ulCodePoint];
    size_t szSlot = prvHashSlot(ulCodePoint);
    while (g_ulHashKey[szSlot] != ulCodePoint) szSlot = (szSlot + 1) & (HUFF_HASH_SIZE - 1);
    return g_usHashIndex[szSlot];
}

/**
 * @brief Heapsort the first @p lCount (code point, frequency) pairs of
 *        g_ulSymCodePoint[]/g_ullSymFreq[] ascending by code point.
 * @param lCount  Number of leading pairs to sort.
 * @note No qsort (no comparator call, no hidden malloc).  Code points are
 *       unique, so the order is total and deterministic.  Sorted order is what
 *       lets the header delta-varint the code points.
 */
static void prvSymTableSortByCodePoint(int lCount)
{
    #define LT(i,j)  (g_ulSymCodePoint[i] < g_ulSymCodePoint[j])
    #define SWP(i,j) do { uint32_t ulTmpCp = g_ulSymCodePoint[i];                 \
                          g_ulSymCodePoint[i] = g_ulSymCodePoint[j];              \
                          g_ulSymCodePoint[j] = ulTmpCp;                          \
                          uint64_t ullTmpFr = g_ullSymFreq[i];                    \
                          g_ullSymFreq[i] = g_ullSymFreq[j];                      \
                          g_ullSymFreq[j] = ullTmpFr; } while (0)

    /* Phase 1: build a max-heap over the pairs. */
    for (int lStart = lCount / 2 - 1; lStart >= 0; lStart--) {
        int lIdx = lStart;
        for (;;) {                                      /* sift down */
            int lLeft = 2 * lIdx + 1, lRight = lLeft + 1, lMax = lIdx;
            if (lLeft  < lCount && LT(lMax, lLeft))  lMax = lLeft;
            if (lRight < lCount && LT(lMax, lRight)) lMax = lRight;
            if (lMax == lIdx) {
                break;
            }
            SWP(lMax, lIdx);
            lIdx = lMax;
        }
    }

    /* Phase 2: repeatedly move the maximum to the tail and re-sift. */
    for (int lEnd = lCount - 1; lEnd > 0; lEnd--) {
        SWP(0, lEnd);
        int lIdx = 0;
        for (;;) {                                      /* sift down */
            int lLeft = 2 * lIdx + 1, lRight = lLeft + 1, lMax = lIdx;
            if (lLeft  < lEnd && LT(lMax, lLeft))  lMax = lLeft;
            if (lRight < lEnd && LT(lMax, lRight)) lMax = lRight;
            if (lMax == lIdx) {
                break;
            }
            SWP(lMax, lIdx);
            lIdx = lMax;
        }
    }
    #undef LT
    #undef SWP
}

/**
 * @brief Materialise the dense code-point alphabet from the histograms.
 *
 * Collect (ASCII lane, then hash slots) -> sort by code point (so the header
 * can delta-varint it) -> return the length.  Called **unconditionally**
 * whenever pass 1 scanned for code points.
 *
 * @return Alphabet size (> 0), or -1 on overflow.
 * @note BUGFIX history: this used to live inside the `auto` estimator behind
 *       an `n_multi > 0` guard, so `--alphabet utf8` on input without any
 *       valid multi-byte sequence ran with an all-zero table.
 */
static int prvSymTableMaterialise(void)
{
    if (g_bAlphabetOverflow) return -1;

    int lCount = 0;
    for (uint32_t ulCp = 0; ulCp < HUFF_ASCII_LIMIT; ulCp++) {
        if (!g_ullAsciiCount[ulCp]) continue;
        if (lCount >= HUFF_MAX_SYMBOLS) return -1;
        g_ulSymCodePoint[lCount] = ulCp;
        g_ullSymFreq[lCount]     = g_ullAsciiCount[ulCp];
        lCount++;
    }
    for (int lSlot = 0; lSlot < HUFF_HASH_SIZE; lSlot++) {
        if (g_ulHashKey[lSlot] == ST_EMPTY) continue;
        if (lCount >= HUFF_MAX_SYMBOLS) return -1;
        g_ulSymCodePoint[lCount] = g_ulHashKey[lSlot];
        g_ullSymFreq[lCount]     = g_ullHashCount[lSlot];
        lCount++;
    }

    prvSymTableSortByCodePoint(lCount);
    return lCount;
}

/**
 * @brief Order-0 Shannon entropy of a histogram, in bits per symbol.
 * @param pullFreq  Frequencies, one per symbol.
 * @param lCount    Number of histogram entries.
 * @param ullTotal  Sum of the frequencies.
 * @return Entropy in bits/symbol — the ideal a Huffman code approaches.
 *         Returns 0.0 when @p ullTotal is 0.
 */
static double prvEntropyBits(const uint64_t *pullFreq, int lCount, uint64_t ullTotal)
{
    if (!ullTotal) return 0.0;
    double dBits = 0.0;
    for (int lIdx = 0; lIdx < lCount; lIdx++) {
        if (!pullFreq[lIdx]) continue;
        double dProb = (double)pullFreq[lIdx] / (double)ullTotal;
        dBits -= dProb * log2(dProb);
    }
    return dBits;
}

/**
 * @brief Exact serialised header size for an alphabet, in bytes.
 * @param pulCodePoint  Code points, ascending (deltas must be non-negative).
 * @param lCount        Alphabet size.
 * @return HUFF_HDR_FIXED + sum over symbols of (varint(delta) + 1 length byte).
 * @note Mirrors the header writer byte for byte; the *stored* decision relies
 *       on that, which is why it is a decision and not a heuristic.
 */
static uint64_t prvHeaderBytesEstimate(const uint32_t *pulCodePoint, int lCount)
{
    uint64_t ullBytes = HUFF_HDR_FIXED;
    uint32_t ulPrev = 0;
    for (int lIdx = 0; lIdx < lCount; lIdx++) {
        ullBytes += (uint64_t)prvVarintLen(pulCodePoint[lIdx] - ulPrev) + 1;
        ulPrev = pulCodePoint[lIdx];
    }
    return ullBytes;
}

/* ── Strategy selection (we have exact frequencies — use them) ────────── */

/**
 * @brief Choose the LUT root width and table-strategy hint for the decoder.
 *
 * The cost model trades primary-table fill cost against the per-symbol
 * extension penalty, weighted by the *measured* probability that a symbol's
 * code is longer than hw.  A table-free canonical decode is chosen when even
 * the best table is not worth HUFF_COST_CANON_PER_SYM per symbol.
 *
 * @param pullFreq       Frequency per dense symbol index.
 * @param pucLen         Code length per dense symbol index.
 * @param lNumSymbols    Alphabet size.
 * @param ullTotal       Total symbols that will be emitted.
 * @param plHWidthOut    [out] Chosen hw hint (1 for degenerate/canon cases).
 * @param peStratOut     [out] HUFF_S_FLAT, HUFF_S_EXT or HUFF_S_CANON.
 * @param pdProbLongOut  [out] P(code length > hw) at the chosen hw
 *                       (0.0 for FLAT, 1.0 for CANON).
 * @note Advisory only: the decoder may override the hint (`--hwidth`,
 *       `--method`) and still decode correctly.
 */
static void prvPickStrategy(const uint64_t *pullFreq, const uint8_t *pucLen, int lNumSymbols,
                            uint64_t ullTotal, int *plHWidthOut, int *peStratOut,
                            double *pdProbLongOut)
{
    int lMaxLen = huff_max_code_len(pucLen, lNumSymbols);

    if (lNumSymbols <= 1) {
        *plHWidthOut = 1; *peStratOut = HUFF_S_FLAT; *pdProbLongOut = 0;
        return;
    }

    /* Short codes: one flat table covers everything, no extension machinery. */
    if (lMaxLen <= HUFF_FLAT_MAX) {
        *plHWidthOut = lMaxLen; *peStratOut = HUFF_S_FLAT; *pdProbLongOut = 0.0;
        return;
    }

    int    lBestHWidth = 8;            /* sane default if the search degenerates */
    double dBestCost   = 1e300, dBestProbLong = 1.0;

    /* hw == lMaxLen would be flat (handled above), so search up to lMaxLen-1. */
    int lHiWidth = lMaxLen - 1;
    if (lHiWidth > HUFF_MAX_HWIDTH) lHiWidth = HUFF_MAX_HWIDTH;

    for (int lHWidth = HUFF_HWIDTH_SEARCH_MIN; lHWidth <= lHiWidth; lHWidth++) {
        uint64_t ullLongFreq = 0;
        for (int lSym = 0; lSym < lNumSymbols; lSym++)
            if (pucLen[lSym] > lHWidth) ullLongFreq += pullFreq[lSym];

        double dProbLong = ullTotal ? (double)ullLongFreq / (double)ullTotal : 0.0;
        double dCost = HUFF_COST_FILL_PER_SLOT * (double)(1u << lHWidth) +
                       (double)ullTotal * (1.0 + HUFF_COST_EXT_PENALTY * dProbLong);
        if (dCost < dBestCost) {
            dBestCost = dCost;
            lBestHWidth = lHWidth;
            dBestProbLong = dProbLong;
        }
    }

    if ((double)ullTotal * HUFF_COST_CANON_PER_SYM < dBestCost) {
        *plHWidthOut = 1; *peStratOut = HUFF_S_CANON; *pdProbLongOut = 1.0;
        return;
    }
    *plHWidthOut = lBestHWidth;
    *peStratOut = HUFF_S_EXT;
    *pdProbLongOut = dBestProbLong;
}

/* ═══ Encode ══════════════════════════════════════════════════════════ */

/* huff_encode() — see huffman.h. */
int huff_encode(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg)
{
    FILE *pxFileIn = fopen(pcInPath, "rb");
    if (!pxFileIn) {
        fprintf(stderr, "encode: cannot open %s\n", pcInPath);
        return HUFF_ERR_IO;
    }

    size_t szWindowSize = pxCfg->szWindowSize ? pxCfg->szWindowSize : HUFF_DEFAULT_WINSZ;
    /* +8 slack: a UTF-8 carry never exceeds 3 bytes, but the margin keeps the
     * "move the tail to the front" logic free of edge cases. */
    uint8_t *pucIoBuf = (uint8_t *)malloc(szWindowSize + 8);
    if (!pucIoBuf) { fclose(pxFileIn); return HUFF_ERR_MEM; }

    const int bWantUtf8 = (pxCfg->eAlphabet != HUFF_ALPHA_BYTE);   /* scan code points? */

    /* ── Pass 1: count bytes and (optionally) code points ───────────── */
    prvSymTableReset();
    uint64_t ullFileSize  = 0;      /* total input bytes                        */
    uint64_t ullCpCount   = 0;      /* code points decoded (UTF-8 scan only)    */
    uint64_t ullEscapes   = 0;      /* invalid bytes mapped to escape symbols   */
    uint64_t ullMultibyte = 0;      /* sequences longer than one byte           */
    size_t   szCarry      = 0;      /* bytes of a split sequence held over      */

    for (;;) {
        size_t szGot = fread(pucIoBuf + szCarry, 1, szWindowSize - szCarry, pxFileIn);
        if (szGot == 0 && szCarry == 0) break;                 /* clean EOF */
        size_t szAvail = szCarry + szGot;
        ullFileSize += szGot;

        /* The byte histogram is unconditional: it is the fallback alphabet and
         * the cost baseline the UTF-8 estimate is compared against. */
        for (size_t szIdx = szCarry; szIdx < szAvail; szIdx++)
            g_ullByteCount[pucIoBuf[szIdx]]++;

        if (!bWantUtf8) {
            szCarry = 0;
            if (szGot == 0) break;
            continue;
        }

        size_t szIdx = 0;
        while (szIdx < szAvail) {
            uint32_t ulCodePoint;
            int lUsed = huff_utf8_decode(pucIoBuf + szIdx, szAvail - szIdx, &ulCodePoint);
            if (lUsed == 0 && szGot != 0) break;               /* truncated: carry it */
            if (lUsed <= 0) {                                  /* invalid, or truncated at EOF */
                ulCodePoint = HUFF_CP_ESCAPE + pucIoBuf[szIdx];
                lUsed = 1;
                ullEscapes++;
            } else if (lUsed > 1) {
                ullMultibyte++;
            }
            prvSymTableBump(ulCodePoint);
            ullCpCount++;
            szIdx += (size_t)lUsed;
        }

        szCarry = szAvail - szIdx;
        if (szCarry) memmove(pucIoBuf, pucIoBuf + szIdx, szCarry);
        if (szGot == 0) { szCarry = 0; break; }                /* EOF: carry was flushed above */
    }

    /* ── Edge case: empty file -> header only, no table, no payload ───── */
    if (ullFileSize == 0) {
        free(pucIoBuf); fclose(pxFileIn);
        FILE *pxFileOut = fopen(pcOutPath, "wb");
        if (!pxFileOut) return HUFF_ERR_IO;
        prvWriteU32(pxFileOut, HUFF_MAGIC);
        prvWriteU8 (pxFileOut, HUFF_VERSION);
        prvWriteU8 (pxFileOut, 0);                 /* flags                   */
        prvWriteU8 (pxFileOut, HUFF_S_FLAT);       /* strategy hint           */
        prvWriteU8 (pxFileOut, 1);                 /* hw_hint: smallest legal */
        prvWriteU8 (pxFileOut, 0);                 /* maxlen                  */
        prvWriteU8 (pxFileOut, 0);                 /* reserved                */
        prvWriteU16(pxFileOut, 0);                 /* nsym                    */
        prvWriteU64(pxFileOut, 0);                 /* orig_bytes              */
        prvWriteU64(pxFileOut, 0);                 /* n_symbols               */
        prvWriteU64(pxFileOut, 0);                 /* comp_bits               */
        fclose(pxFileOut);
        if (pxCfg->bVerbose) fprintf(stderr, "alphabet   : none (empty input)\n");
        return HUFF_OK;
    }

    /* ── Materialise the code-point alphabet (ALWAYS, if we scanned) ─── */
    int lUtf8Count = bWantUtf8 ? prvSymTableMaterialise() : -1;
    int bUtf8Ok    = (lUtf8Count > 0);

    /* ── Estimate both alphabets: exact header + order-0 entropy ─────── */
    double dEstByte, dEstUtf8 = -1.0;   /* bytes; -1 => "not applicable" */
    {
        uint32_t ulByteCp[256]; uint64_t ullByteFreq[256]; int lByteCount = 0;
        for (int lByte = 0; lByte < 256; lByte++) {
            if (!g_ullByteCount[lByte]) continue;
            ulByteCp[lByteCount]    = (uint32_t)lByte;
            ullByteFreq[lByteCount] = g_ullByteCount[lByte];
            lByteCount++;
        }
        dEstByte = (double)prvHeaderBytesEstimate(ulByteCp, lByteCount) +
                   (double)ullFileSize * prvEntropyBits(ullByteFreq, lByteCount, ullFileSize) / 8.0;
    }
    if (bUtf8Ok)
        dEstUtf8 = (double)prvHeaderBytesEstimate(g_ulSymCodePoint, lUtf8Count) +
                   (double)ullCpCount * prvEntropyBits(g_ullSymFreq, lUtf8Count, ullCpCount) / 8.0;

    /* ── Decide which alphabet to use ────────────────────────────────── */
    int bUseUtf8;
    if (pxCfg->eAlphabet == HUFF_ALPHA_BYTE) {
        bUseUtf8 = 0;
    } else if (pxCfg->eAlphabet == HUFF_ALPHA_UTF8) {
        if (!bUtf8Ok) {                         /* forced utf8 + overflow = hard error */
            free(pucIoBuf); fclose(pxFileIn);
            fprintf(stderr, "encode: alphabet overflow (>%d code points); "
                            "rebuild with -DHUFF_MAX_SYMBOLS=N\n", HUFF_MAX_SYMBOLS);
            return HUFF_ERR_ALPHA;
        }
        bUseUtf8 = 1;
    } else {  /* auto: pure-ASCII input encodes identically in byte mode and
               * skips the UTF-8 decode at both ends, so require multibyte. */
        bUseUtf8 = bUtf8Ok && ullMultibyte > 0 && dEstUtf8 < dEstByte;
        if (pxCfg->bVerbose && bWantUtf8 && g_bAlphabetOverflow)
            fprintf(stderr,
                "alphabet   : byte  (FALLBACK: the utf8 alphabet overflowed at "
                ">%d distinct code points — rebuild with SYMS=16384 to keep the\n"
                "             code-point alphabet for this input)\n",
                HUFF_MAX_SYMBOLS);
    }

    /* ── Build the dense alphabet + the pass-2 lookup maps ───────────── */
    int      lNumSymbols;      /* dense alphabet size      */
    uint64_t ullSymbolsToEmit; /* symbols pass 2 will emit */
    if (bUseUtf8) {
        lNumSymbols = lUtf8Count;
        ullSymbolsToEmit = ullCpCount;
        /* Point every histogram slot at its dense index so prvSymTableFind()
         * is a single probe in the hot loop. */
        for (int lIdx = 0; lIdx < lNumSymbols; lIdx++) {
            uint32_t ulCodePoint = g_ulSymCodePoint[lIdx];
            if (ulCodePoint < HUFF_ASCII_LIMIT) {
                g_usAsciiIndex[ulCodePoint] = (uint16_t)lIdx;
            } else {
                size_t szSlot = prvHashSlot(ulCodePoint);
                while (g_ulHashKey[szSlot] != ulCodePoint)
                    szSlot = (szSlot + 1) & (HUFF_HASH_SIZE - 1);
                g_usHashIndex[szSlot] = (uint16_t)lIdx;
            }
        }
    } else {
        lNumSymbols = 0;
        for (int lByte = 0; lByte < 256; lByte++) {
            if (!g_ullByteCount[lByte]) continue;
            g_ulSymCodePoint[lNumSymbols] = (uint32_t)lByte;
            g_ullSymFreq[lNumSymbols]     = g_ullByteCount[lByte];
            g_usByteIndex[lByte]          = (uint16_t)lNumSymbols;
            lNumSymbols++;
        }
        ullSymbolsToEmit = ullFileSize;     /* one symbol per byte */
    }

    /* ── Invariant: the table must account for every symbol we emit ───
     *  Cheap (O(n)) tripwire for "table not built" / "table out of sync with
     *  the stream" — the exact bug class the diff matrix caught. */
    {
        uint64_t ullFreqSum = 0;
        for (int lIdx = 0; lIdx < lNumSymbols; lIdx++) ullFreqSum += g_ullSymFreq[lIdx];
        if (lNumSymbols == 0 || ullFreqSum != ullSymbolsToEmit) {
            fprintf(stderr, "encode: internal error: symbol table inconsistent "
                            "(n=%d, sum(freq)=%llu, symbols=%llu)\n",
                    lNumSymbols, (unsigned long long)ullFreqSum,
                    (unsigned long long)ullSymbolsToEmit);
            free(pucIoBuf); fclose(pxFileIn);
            return HUFF_ERR_FMT;
        }
    }

    /* ── Lengths, limiting, canonical codes ──────────────────────────── */
    int lLimit = pxCfg->lLimit > 0 ? pxCfg->lLimit : HUFF_MAX_CODE_LEN;
    int lRc = huff_build_lengths(g_ullSymFreq, lNumSymbols, g_ucCodeLen, lLimit);
    if (lRc) { free(pucIoBuf); fclose(pxFileIn); return lRc; }

    huff_gen_canonical(g_ucCodeLen, lNumSymbols, g_xCodes);
    int lMaxLen = huff_max_code_len(g_ucCodeLen, lNumSymbols);

    uint64_t ullCompressedBits = 0;   /* exact payload size: sum(freq * len) */
    for (int lIdx = 0; lIdx < lNumSymbols; lIdx++)
        ullCompressedBits += g_ullSymFreq[lIdx] * (uint64_t)g_ucCodeLen[lIdx];

    /* ── Stored fallback: cap worst-case expansion at +36 bytes ───────
     *  Both terms are exact (prvHeaderBytesEstimate mirrors the writer,
     *  ullCompressedBits is counted), so the decision is not a heuristic. */
    uint64_t ullHdrBytes     = prvHeaderBytesEstimate(g_ulSymCodePoint, lNumSymbols);
    uint64_t ullPayloadBytes = (ullCompressedBits + 7) / 8;
    int      bStored = (ullHdrBytes + ullPayloadBytes) >= (HUFF_HDR_FIXED + ullFileSize);

    FILE *pxFileOut = fopen(pcOutPath, "wb");
    if (!pxFileOut) { free(pucIoBuf); fclose(pxFileIn); return HUFF_ERR_IO; }

    /* ── Stored block: header + a verbatim copy ──────────────────────── */
    if (bStored) {
        prvWriteU32(pxFileOut, HUFF_MAGIC);
        prvWriteU8 (pxFileOut, HUFF_VERSION);
        prvWriteU8 (pxFileOut, HUFF_F_STORED);
        prvWriteU8 (pxFileOut, HUFF_S_FLAT);
        prvWriteU8 (pxFileOut, 0);                      /* hw_hint: unused    */
        prvWriteU8 (pxFileOut, 0);                      /* maxlen:  unused    */
        prvWriteU8 (pxFileOut, 0);                      /* reserved           */
        prvWriteU16(pxFileOut, 0);                      /* nsym: none         */
        prvWriteU64(pxFileOut, ullFileSize);            /* orig_bytes         */
        prvWriteU64(pxFileOut, ullFileSize);            /* n_symbols == bytes */
        prvWriteU64(pxFileOut, ullFileSize * 8u);       /* comp_bits          */

        rewind(pxFileIn);
        size_t szGot;
        int bWriteErr = 0;
        while ((szGot = fread(pucIoBuf, 1, szWindowSize, pxFileIn)) > 0)
            if (fwrite(pucIoBuf, 1, szGot, pxFileOut) != szGot) { bWriteErr = 1; break; }

        free(pucIoBuf); fclose(pxFileIn);
        if (fclose(pxFileOut) || bWriteErr) return HUFF_ERR_IO;   /* fclose reports ENOSPC */

        if (pxCfg->bVerbose)
            fprintf(stderr,
                "alphabet   : stored (coding would expand: %llu >= %llu bytes)\n"
                "original   : %llu bytes\n"
                "compressed : %llu bytes (header %d + payload %llu)\n"
                "ratio      : %.2f%%\n",
                (unsigned long long)(ullHdrBytes + ullPayloadBytes),
                (unsigned long long)(HUFF_HDR_FIXED + ullFileSize),
                (unsigned long long)ullFileSize,
                (unsigned long long)(HUFF_HDR_FIXED + ullFileSize),
                HUFF_HDR_FIXED, (unsigned long long)ullFileSize,
                100.0 * (double)(HUFF_HDR_FIXED + ullFileSize) / (double)ullFileSize);
        return HUFF_OK;
    }

    int lHWidthHint, eStrategy;
    double dProbLong;
    prvPickStrategy(g_ullSymFreq, g_ucCodeLen, lNumSymbols, ullSymbolsToEmit,
                    &lHWidthHint, &eStrategy, &dProbLong);

    /* ── Header ──────────────────────────────────────────────────────── */
    prvWriteU32(pxFileOut, HUFF_MAGIC);
    prvWriteU8 (pxFileOut, HUFF_VERSION);
    prvWriteU8 (pxFileOut, (uint8_t)(bUseUtf8 ? HUFF_F_UTF8 : 0));
    prvWriteU8 (pxFileOut, (uint8_t)eStrategy);
    prvWriteU8 (pxFileOut, (uint8_t)lHWidthHint);
    prvWriteU8 (pxFileOut, (uint8_t)lMaxLen);
    prvWriteU8 (pxFileOut, 0);                              /* reserved */
    prvWriteU16(pxFileOut, (uint16_t)lNumSymbols);
    prvWriteU64(pxFileOut, ullFileSize);
    prvWriteU64(pxFileOut, ullSymbolsToEmit);
    prvWriteU64(pxFileOut, ullCompressedBits);

    /* Symbol table: code points are sorted, so deltas are small positive
     * numbers that varint into ~1 byte each for dense alphabets. */
    {
        uint32_t ulPrev = 0;
        for (int lIdx = 0; lIdx < lNumSymbols; lIdx++) {
            prvWriteVarint(pxFileOut, g_ulSymCodePoint[lIdx] - ulPrev);
            prvWriteU8    (pxFileOut, g_ucCodeLen[lIdx]);
            ulPrev = g_ulSymCodePoint[lIdx];
        }
    }
    long lHdrBytesWritten = ftell(pxFileOut);      /* for the verbose report */

    /* ── Pass 2: re-read the input and emit codes ────────────────────── */
    rewind(pxFileIn);
    huff_bs_t xBs;
    if (huff_bs_open_write(&xBs, pxFileOut, szWindowSize) != HUFF_OK) {
        free(pucIoBuf); fclose(pxFileIn); fclose(pxFileOut);
        return HUFF_ERR_MEM;
    }

    if (!bUseUtf8) {
        /* Byte alphabet: one array lookup per input byte, no state. */
        size_t szGot;
        while ((szGot = fread(pucIoBuf, 1, szWindowSize, pxFileIn)) > 0)
            for (size_t szIdx = 0; szIdx < szGot; szIdx++) {
                int lSymIdx = g_usByteIndex[pucIoBuf[szIdx]];
                huff_bs_write(&xBs, g_xCodes[lSymIdx].ulBits, g_xCodes[lSymIdx].ucLength);
            }
    } else {
        /* UTF-8 alphabet: same carry discipline as pass 1, so the symbol
         * sequence is identical and ullSymbolsToEmit stays exact. */
        szCarry = 0;
        for (;;) {
            size_t szGot = fread(pucIoBuf + szCarry, 1, szWindowSize - szCarry, pxFileIn);
            if (szGot == 0 && szCarry == 0) break;
            size_t szAvail = szCarry + szGot, szIdx = 0;

            while (szIdx < szAvail) {
                uint32_t ulCodePoint;
                int lUsed = huff_utf8_decode(pucIoBuf + szIdx, szAvail - szIdx, &ulCodePoint);
                if (lUsed == 0 && szGot != 0) break;                  /* truncated: carry */
                if (lUsed <= 0) {
                    ulCodePoint = HUFF_CP_ESCAPE + pucIoBuf[szIdx];
                    lUsed = 1;
                }
                int lSymIdx = prvSymTableFind(ulCodePoint);
                huff_bs_write(&xBs, g_xCodes[lSymIdx].ulBits, g_xCodes[lSymIdx].ucLength);
                szIdx += (size_t)lUsed;
            }

            szCarry = szAvail - szIdx;
            if (szCarry) memmove(pucIoBuf, pucIoBuf + szIdx, szCarry);
            if (szGot == 0) { szCarry = 0; break; }
        }
    }

    /* Flush, THEN sample the error flag, THEN close.  huff_bs_close() zeroes
     * the whole object (including bError), so sampling after close — as the
     * original did — always read 0 and short payload writes went unreported.
     * huff_bs_flush() is idempotent, so the flush inside close is a no-op. */
    huff_bs_flush(&xBs);
    int bWriteErr = xBs.bError;
    huff_bs_close(&xBs);

    free(pucIoBuf); fclose(pxFileIn);
    if (fclose(pxFileOut) || bWriteErr) return HUFF_ERR_IO;

    if (pxCfg->bVerbose) {
        char cUtf8Est[32];
        if (dEstUtf8 < 0) snprintf(cUtf8Est, sizeof cUtf8Est, "n/a");
        else              snprintf(cUtf8Est, sizeof cUtf8Est, "%.0f B", dEstUtf8);
        fprintf(stderr,
            "alphabet   : %s   (est: utf8 %s vs byte %.0f B)\n"
            "symbols    : %d unique, %llu emitted (escapes %llu, multibyte %llu)\n"
            "code length: max %d (limit %d)\n"
            "strategy   : %s  hw=%d  P(len>hw)=%.4f%%\n"
            "original   : %llu bytes\n"
            "compressed : %llu bytes (header %ld + payload %llu)\n"
            "ratio      : %.2f%%\n",
            bUseUtf8 ? "utf8" : "byte", cUtf8Est, dEstByte,
            lNumSymbols, (unsigned long long)ullSymbolsToEmit,
            (unsigned long long)ullEscapes, (unsigned long long)ullMultibyte,
            lMaxLen, lLimit,
            huff_strategy_name(eStrategy), lHWidthHint, 100.0 * dProbLong,
            (unsigned long long)ullFileSize,
            (unsigned long long)((uint64_t)lHdrBytesWritten + ullPayloadBytes),
            lHdrBytesWritten, (unsigned long long)ullPayloadBytes,
            100.0 * (double)((uint64_t)lHdrBytesWritten + ullPayloadBytes) / (double)ullFileSize);
    }
    return HUFF_OK;
}