/**
 * @file decode.c
 * @brief Header parsing, validation, and the three decoders.
 *
 * @par Policy
 * A decoder that deletes or refuses to write its output on a size mismatch
 * hides exactly the bugs the external diff harness exists to find.  So: **we
 * report, we do not guard.**  Correctness is established outside the coder, by
 * diffing in/<rel> against out/dec/<rel>.
 *
 * Public API contracts live in huffman.h.
 */
#include "huffman.h"

/* ── LE readers ───────────────────────────────────────────────────────── */

/**
 * @brief Read one byte from @p pxFile.
 * @param pxFile  Source stream.
 * @param pucOut  [out] Byte read; written only on success.
 * @return 0 on success, -1 at end of file.
 */
static int prvReadU8(FILE *pxFile, uint8_t *pucOut)
{
    int lCh = fgetc(pxFile);
    if (lCh == EOF) return -1;
    *pucOut = (uint8_t)lCh;
    return 0;
}

/**
 * @brief Read a little-endian uint16 from @p pxFile.
 * @param pxFile  Source stream.
 * @param pusOut  [out] Value read; written only on success.
 * @return 0 on success, -1 on a short read.
 */
static int prvReadU16(FILE *pxFile, uint16_t *pusOut)
{
    uint8_t ucBuf[2];
    if (fread(ucBuf, 1, 2, pxFile) != 2) return -1;
    *pusOut = (uint16_t)(ucBuf[0] | (ucBuf[1] << 8));
    return 0;
}

/**
 * @brief Read a little-endian uint32 from @p pxFile.
 * @param pxFile  Source stream.
 * @param pulOut  [out] Value read; written only on success.
 * @return 0 on success, -1 on a short read.
 */
static int prvReadU32(FILE *pxFile, uint32_t *pulOut)
{
    uint8_t ucBuf[4];
    if (fread(ucBuf, 1, 4, pxFile) != 4) return -1;
    *pulOut = 0;
    for (int lIdx = 0; lIdx < 4; lIdx++)
        *pulOut |= (uint32_t)ucBuf[lIdx] << (lIdx * 8);
    return 0;
}

/**
 * @brief Read a little-endian uint64 from @p pxFile.
 * @param pxFile   Source stream.
 * @param pullOut  [out] Value read; written only on success.
 * @return 0 on success, -1 on a short read.
 */
static int prvReadU64(FILE *pxFile, uint64_t *pullOut)
{
    uint8_t ucBuf[8];
    if (fread(ucBuf, 1, 8, pxFile) != 8) return -1;
    *pullOut = 0;
    for (int lIdx = 0; lIdx < 8; lIdx++)
        *pullOut |= (uint64_t)ucBuf[lIdx] << (lIdx * 8);
    return 0;
}

/**
 * @brief Read a varint written by encode.c's prvWriteVarint().
 * @param pxFile  Source stream.
 * @param pulOut  [out] Decoded value; written only on success.
 * @return 0 on success; -1 on EOF or on a value longer than
 *         HUFF_VARINT_MAX_BYTES (which cannot encode a valid uint32 delta —
 *         treated as header corruption by the caller).
 */
static int prvReadVarint(FILE *pxFile, uint32_t *pulOut)
{
    uint32_t ulAccum = 0;
    int lShift = 0;
    for (int lByteIdx = 0; lByteIdx < HUFF_VARINT_MAX_BYTES; lByteIdx++) {
        uint8_t ucByte;
        if (prvReadU8(pxFile, &ucByte)) return -1;
        ulAccum |= (uint32_t)(ucByte & HUFF_VARINT_PAYLOAD_MASK) << lShift;
        if (!(ucByte & HUFF_VARINT_CONT_FLAG)) {
            *pulOut = ulAccum;
            return 0;
        }
        lShift += HUFF_VARINT_PAYLOAD_BITS;
    }
    return -1;                                  /* overlong: corrupt header */
}

static huff_hdr_t  g_xHdr;                      /**< Header scratch (~20 KiB .bss). */
static huff_code_t g_xCodes[HUFF_MAX_SYMBOLS];  /**< Regenerated canonical codes.   */

/* huff_hdr_scratch() — see huffman.h. */
huff_hdr_t *huff_hdr_scratch(void) { return &g_xHdr; }

/* ═══ Header ══════════════════════════════════════════════════════════ */

/* huff_read_header() — see huffman.h. */
int huff_read_header(FILE *pxFile, huff_hdr_t *pxHdr)
{
    uint32_t ulMagic;
    uint8_t  ucReserved;
    if (prvReadU32(pxFile, &ulMagic)             || prvReadU8(pxFile, &pxHdr->ucVersion)  ||
        prvReadU8 (pxFile, &pxHdr->ucFlags)      || prvReadU8(pxFile, &pxHdr->ucStrategy) ||
        prvReadU8 (pxFile, &pxHdr->ucHWidthHint) || prvReadU8(pxFile, &pxHdr->ucMaxLen)   ||
        prvReadU8 (pxFile, &ucReserved)          || prvReadU16(pxFile, &pxHdr->usNumSymbols) ||
        prvReadU64(pxFile, &pxHdr->ullOrigBytes) || prvReadU64(pxFile, &pxHdr->ullSymbolCount) ||
        prvReadU64(pxFile, &pxHdr->ullCompressedBits))
        return HUFF_ERR_IO;

    if (ulMagic != HUFF_MAGIC) {
        fprintf(stderr, "decode: bad magic\n");
        return HUFF_ERR_FMT;
    }
    if (pxHdr->ucVersion != HUFF_VERSION) {
        fprintf(stderr, "decode: version %u unsupported (need %d)\n",
                pxHdr->ucVersion, HUFF_VERSION);
        return HUFF_ERR_FMT;
    }
    if (pxHdr->ucFlags & ~(unsigned)HUFF_F_KNOWN) {
        fprintf(stderr, "decode: unknown header flags 0x%02X\n", pxHdr->ucFlags);
        return HUFF_ERR_FMT;                    /* never silently mis-decode */
    }
    if ((pxHdr->ucFlags & HUFF_F_STORED) && pxHdr->usNumSymbols) {
        fprintf(stderr, "decode: stored block must carry no symbol table\n");
        return HUFF_ERR_FMT;
    }
    if (pxHdr->usNumSymbols > HUFF_MAX_SYMBOLS) {
        fprintf(stderr, "decode: nsym %u > cap\n", pxHdr->usNumSymbols);
        return HUFF_ERR_ALPHA;                  /* rebuild with a larger SYMS */
    }

    /* Symbol table: ascending code points stored as varint deltas. */
    uint32_t ulPrevCodePoint = 0;
    for (int lIdx = 0; lIdx < pxHdr->usNumSymbols; lIdx++) {
        uint32_t ulDelta;
        uint8_t  ucLen;
        if (prvReadVarint(pxFile, &ulDelta) || prvReadU8(pxFile, &ucLen)) return HUFF_ERR_IO;
        if (!ucLen || ucLen > HUFF_MAX_CODE_LEN) return HUFF_ERR_FMT;   /* impossible length */
        ulPrevCodePoint += ulDelta;
        pxHdr->ulCodePoint[lIdx] = ulPrevCodePoint;
        pxHdr->ucCodeLen[lIdx]   = ucLen;
    }
    return HUFF_OK;
}

/* ═══ Shared prologue ═════════════════════════════════════════════════ */

/**
 * @brief Open input, parse the header, then open output — in that order.
 *
 * Output is opened **last** so a malformed input cannot truncate a good file.
 *
 * @param pcInPath   Encoded input path.
 * @param pcOutPath  Decoded output path; truncated/created on success.
 * @param pxHdr      [out] Parsed header.
 * @param ppxFileIn  [out] Opened input stream.  On a non-OK return it has
 *                   already been closed; on HUFF_OK the caller owns it.
 * @param ppxFileOut [out] Opened output stream; valid only on HUFF_OK, and
 *                   then owned by the caller.
 * @retval HUFF_OK      Both streams open, header parsed.
 * @retval HUFF_ERR_IO  Either open failed, or the header was truncated.
 * @retval other        Any huff_read_header() error code, passed through.
 */
static int prvOpenPair(const char *pcInPath, const char *pcOutPath, huff_hdr_t *pxHdr,
                       FILE **ppxFileIn, FILE **ppxFileOut)
{
    *ppxFileIn = fopen(pcInPath, "rb");
    if (!*ppxFileIn) {
        fprintf(stderr, "decode: cannot open %s\n", pcInPath);
        return HUFF_ERR_IO;
    }

    int lRc = huff_read_header(*ppxFileIn, pxHdr);
    if (lRc) { fclose(*ppxFileIn); return lRc; }

    *ppxFileOut = fopen(pcOutPath, "wb");
    if (!*ppxFileOut) { fclose(*ppxFileIn); return HUFF_ERR_IO; }
    return HUFF_OK;
}

/**
 * @brief Copy exactly @p ullBytes bytes from @p pxFileIn to @p pxFileOut.
 * @param pxFileIn      Source stream, positioned at the payload.
 * @param pxFileOut     Destination stream.
 * @param ullBytes      Exact number of bytes to transfer.
 * @param szWindowSize  Copy buffer size to allocate.
 * @retval HUFF_OK      All bytes copied.
 * @retval HUFF_ERR_MEM Copy buffer allocation failed.
 * @retval HUFF_ERR_IO  Short read (truncated payload) or short write.
 */
static int prvCopyBytes(FILE *pxFileIn, FILE *pxFileOut, uint64_t ullBytes, size_t szWindowSize)
{
    uint8_t *pucBuf = (uint8_t *)malloc(szWindowSize);
    if (!pucBuf) return HUFF_ERR_MEM;

    while (ullBytes) {
        size_t szWant = (ullBytes < (uint64_t)szWindowSize) ? (size_t)ullBytes : szWindowSize;
        size_t szGot  = fread(pucBuf, 1, szWant, pxFileIn);
        if (!szGot) { free(pucBuf); return HUFF_ERR_IO; }                   /* truncated */
        if (fwrite(pucBuf, 1, szGot, pxFileOut) != szGot) {
            free(pucBuf);
            return HUFF_ERR_IO;
        }
        ullBytes -= szGot;
    }
    free(pucBuf);
    return HUFF_OK;
}

/* ═══ LUT / canonical decoder (one unified hot loop) ══════════════════ */

/**
 * @brief Table-driven decode; @p bForceCanon turns the LUT off entirely.
 *
 * Both `--method lut` and `--method canon` run this one loop: the difference
 * is only whether huff_lut_build() populates a primary table or marks every
 * slot SLOW.  One loop means one place to get the bit accounting right.
 *
 * @param pcIn Path    Encoded input path.
 * @param pcOutPath    Decoded output path; truncated/created.
 * @param pxCfg        Configuration.  Consulted fields: lHWidth (0 = obey the
 *                     header hint), szWindowSize, bVerbose.
 * @param bForceCanon  Non-zero: skip the LUT and decode everything through
 *                     huff_canon_decode().
 * @retval HUFF_OK        Decoded; size mismatches are warned on stderr, never
 *                        failed (the output is written regardless).
 * @retval HUFF_ERR_IO    Open failure or truncated input.
 * @retval HUFF_ERR_MEM   I/O window or write buffer allocation failed.
 * @retval HUFF_ERR_FMT   Invalid header or corrupt payload.
 * @retval HUFF_ERR_ALPHA Header's symbol table exceeds this build's cap.
 */
static int prvDecodeTabled(const char *pcInPath, const char *pcOutPath,
                           const huff_cfg_t *pxCfg, int bForceCanon)
{
    huff_hdr_t *pxHdr = &g_xHdr;
    FILE *pxFileIn, *pxFileOut;
    int lRc = prvOpenPair(pcInPath, pcOutPath, pxHdr, &pxFileIn, &pxFileOut);
    if (lRc) return lRc;

    /* Empty stream: the header alone is the whole file. */
    if (pxHdr->ullSymbolCount == 0) { fclose(pxFileIn); fclose(pxFileOut); return HUFF_OK; }

    huff_gen_canonical(pxHdr->ucCodeLen, pxHdr->usNumSymbols, g_xCodes);

    /* hwidth: explicit --hwidth wins; otherwise obey the encoder's hint. */
    int lHWidth = pxCfg->lHWidth ? pxCfg->lHWidth : pxHdr->ucHWidthHint;
    /* The encoder decided a LUT was not worth it, and the caller did not
     * insist on a width: honour that. */
    if (pxHdr->ucStrategy == HUFF_S_CANON && !pxCfg->lHWidth) bForceCanon = 1;

    huff_lut_t *pxLut = huff_lut_instance();
    lRc = huff_lut_build(pxLut, pxHdr->ucCodeLen, g_xCodes, pxHdr->usNumSymbols,
                         lHWidth, bForceCanon);
    if (lRc) { fclose(pxFileIn); fclose(pxFileOut); return lRc; }

    size_t szWindowSize = pxCfg->szWindowSize ? pxCfg->szWindowSize : HUFF_DEFAULT_WINSZ;

    /* ── Stored block: a verbatim copy, no bit stream involved ───────── */
    if (pxHdr->ucFlags & HUFF_F_STORED) {
        lRc = prvCopyBytes(pxFileIn, pxFileOut, pxHdr->ullOrigBytes, szWindowSize);
        fclose(pxFileIn); fclose(pxFileOut);
        if (pxCfg->bVerbose)
            fprintf(stderr, "method     : stored (no coding)\noutput     : %llu bytes\n",
                    (unsigned long long)pxHdr->ullOrigBytes);
        return lRc;
    }

    huff_bs_t xBs;
    if (huff_bs_open_read(&xBs, pxFileIn, szWindowSize) != HUFF_OK) {
        fclose(pxFileIn); fclose(pxFileOut);
        return HUFF_ERR_MEM;
    }
    /* +8 slack so a 4-byte emit never needs a bounds check mid-symbol. */
    uint8_t *pucWriteBuf = (uint8_t *)malloc(szWindowSize + 8);
    if (!pucWriteBuf) {
        huff_bs_close(&xBs); fclose(pxFileIn); fclose(pxFileOut);
        return HUFF_ERR_MEM;
    }

    /* Hoist everything the hot loop touches out of the structs. */
    const huff_lut_entry_t *pxPrimary = pxLut->xPrimary, *pxExt = pxLut->xExt;
    const int       lPrimaryWidth   = pxLut->lHWidth;
    const int       bUtf8           = (pxHdr->ucFlags & HUFF_F_UTF8) != 0;
    const uint32_t *pulCodePointMap = pxHdr->ulCodePoint;   /* dense index -> symbol */

    size_t   szWritePos = 0;
    uint64_t ullDecoded = 0, ullBytesWritten = 0;

    for (uint64_t ullSym = 0; ullSym < pxHdr->ullSymbolCount; ullSym++) {
        huff_lut_entry_t xEntry = pxPrimary[huff_bs_peek(&xBs, lPrimaryWidth)];
        unsigned ulSymbolIndex;

        if (HUFF_LIKELY(xEntry.ucFlags == 0)) {               /* direct hit */
            ulSymbolIndex = xEntry.usValue;
            huff_bs_skip(&xBs, xEntry.ucLength);
        } else if (xEntry.ucFlags & HUFF_LUT_EXT) {           /* sub-table */
            huff_bs_skip(&xBs, lPrimaryWidth);                /* prefix consumed */
            huff_lut_entry_t xSubEntry = pxExt[xEntry.usValue + huff_bs_peek(&xBs, xEntry.ucLength)];
            ulSymbolIndex = xSubEntry.usValue;
            huff_bs_skip(&xBs, xSubEntry.ucLength);
        } else {                                              /* shared slow path */
            int lSym = huff_canon_decode(pxLut, &xBs);
            if (lSym < 0) { lRc = HUFF_ERR_FMT; break; }      /* corrupt payload */
            ulSymbolIndex = (unsigned)lSym;
        }

        int lEmitted = huff_sym_emit(bUtf8, pulCodePointMap[ulSymbolIndex], pucWriteBuf + szWritePos);
        szWritePos      += (size_t)lEmitted;
        ullBytesWritten += (uint64_t)lEmitted;
        ullDecoded++;
        if (szWritePos + 4 > szWindowSize) {
            fwrite(pucWriteBuf, 1, szWritePos, pxFileOut);
            szWritePos = 0;
        }
    }
    if (szWritePos) fwrite(pucWriteBuf, 1, szWritePos, pxFileOut);

    free(pucWriteBuf);
    huff_bs_close(&xBs);
    fclose(pxFileIn); fclose(pxFileOut);

    /*  NOTE: we report, we do not guard.  A coder that deletes or refuses to
     *  write its output on mismatch hides exactly the bugs the external diff
     *  harness exists to find.                                            */
    if (ullBytesWritten != pxHdr->ullOrigBytes || ullDecoded != pxHdr->ullSymbolCount)
        fprintf(stderr, "decode: WARNING size mismatch (%llu/%llu bytes, %llu/%llu symbols)\n",
                (unsigned long long)ullBytesWritten, (unsigned long long)pxHdr->ullOrigBytes,
                (unsigned long long)ullDecoded,      (unsigned long long)pxHdr->ullSymbolCount);

    if (pxCfg->bVerbose) {
        fprintf(stderr,
            "method     : %s  hw=%d  maxlen=%d  (header hint: %s hw=%d)\n"
            "tables     : primary %u entries, %u sub-tables / %u entries, %u slow prefixes\n"
            "             %zu bytes live, %zu bytes static\n"
            "P(ext)     : %.4f%%   P(slow): %.4f%%   (Kraft-weighted)\n"
            "output     : %llu bytes / %llu symbols (%s alphabet)\n",
            huff_strategy_name(pxLut->eStrategy), pxLut->lHWidth, pxLut->lMaxLen,
            huff_strategy_name(pxHdr->ucStrategy), pxHdr->ucHWidthHint,
            1u << pxLut->lHWidth, pxLut->ulNumExtTables, pxLut->ulExtEntriesUsed,
            pxLut->ulNumSlowPrefixes,
            pxLut->szLiveBytes, huff_lut_static_bytes(),
            100.0 * pxLut->dProbExt, 100.0 * pxLut->dProbSlow,
            (unsigned long long)ullBytesWritten, (unsigned long long)ullDecoded,
            bUtf8 ? "utf8" : "byte");
    }
    return lRc;
}

/* huff_decode_lut() — see huffman.h. */
int huff_decode_lut(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg)
{
    return prvDecodeTabled(pcInPath, pcOutPath, pxCfg, 0);
}

/* huff_decode_canon() — see huffman.h. */
int huff_decode_canon(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg)
{
    return prvDecodeTabled(pcInPath, pcOutPath, pxCfg, 1);
}

/* ═══ Bitwise tree-walk decoder (independent oracle) ══════════════════ */

/* huff_decode_bitwise() — see huffman.h. */
int huff_decode_bitwise(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg)
{
    huff_hdr_t *pxHdr = &g_xHdr;
    FILE *pxFileIn, *pxFileOut;
    int lRc = prvOpenPair(pcInPath, pcOutPath, pxHdr, &pxFileIn, &pxFileOut);
    if (lRc) return lRc;

    if (pxHdr->ullSymbolCount == 0) { fclose(pxFileIn); fclose(pxFileOut); return HUFF_OK; }

    huff_gen_canonical(pxHdr->ucCodeLen, pxHdr->usNumSymbols, g_xCodes);
    huff_tree_t *pxTree = huff_tree_scratch();
    int lRootIndex = huff_rebuild_tree(g_xCodes, pxHdr->usNumSymbols, pxTree);

    size_t szWindowSize = pxCfg->szWindowSize ? pxCfg->szWindowSize : HUFF_DEFAULT_WINSZ;

    if (pxHdr->ucFlags & HUFF_F_STORED) {
        lRc = prvCopyBytes(pxFileIn, pxFileOut, pxHdr->ullOrigBytes, szWindowSize);
        fclose(pxFileIn); fclose(pxFileOut);
        if (pxCfg->bVerbose)
            fprintf(stderr, "method     : stored (no coding)\noutput     : %llu bytes\n",
                    (unsigned long long)pxHdr->ullOrigBytes);
        return lRc;
    }

    huff_bs_t xBs;
    huff_bs_open_read(&xBs, pxFileIn, szWindowSize);
    uint8_t *pucWriteBuf = (uint8_t *)malloc(szWindowSize + 8);
    if (!pucWriteBuf) {
        huff_bs_close(&xBs); fclose(pxFileIn); fclose(pxFileOut);
        return HUFF_ERR_MEM;
    }

    const int bUtf8 = (pxHdr->ucFlags & HUFF_F_UTF8) != 0;
    size_t   szWritePos = 0;
    uint64_t ullBytesWritten = 0;

    for (uint64_t ullSym = 0; ullSym < pxHdr->ullSymbolCount; ullSym++) {
        int lCurNode = lRootIndex;
        for (;;) {                                      /* walk to a leaf */
            int lBit  = (int)huff_bs_read(&xBs, 1);
            int lNext = lBit ? pxTree->xNodePool[lCurNode].usRightChild
                             : pxTree->xNodePool[lCurNode].usLeftChild;
            if (lNext == HUFF_NIL) { lRc = HUFF_ERR_FMT; goto done; }   /* corrupt */
            lCurNode = lNext;
            if (pxTree->xNodePool[lCurNode].usLeftChild  == HUFF_NIL &&
                pxTree->xNodePool[lCurNode].usRightChild == HUFF_NIL) break;
        }

        int lEmitted = huff_sym_emit(bUtf8,
                                     pxHdr->ulCodePoint[pxTree->xNodePool[lCurNode].usSymbolIndex],
                                     pucWriteBuf + szWritePos);
        szWritePos      += (size_t)lEmitted;
        ullBytesWritten += (uint64_t)lEmitted;
        if (szWritePos + 4 > szWindowSize) {
            fwrite(pucWriteBuf, 1, szWritePos, pxFileOut);
            szWritePos = 0;
        }
    }

done:
    if (szWritePos) fwrite(pucWriteBuf, 1, szWritePos, pxFileOut);   /* always write what we have */
    free(pucWriteBuf);
    huff_bs_close(&xBs);
    fclose(pxFileIn); fclose(pxFileOut);

    if (!lRc && ullBytesWritten != pxHdr->ullOrigBytes)
        fprintf(stderr, "decode: WARNING size mismatch (%llu/%llu)\n",
                (unsigned long long)ullBytesWritten, (unsigned long long)pxHdr->ullOrigBytes);
    if (pxCfg->bVerbose)
        fprintf(stderr, "method     : bitwise (tree walk)\n"
                        "output     : %llu bytes\n", (unsigned long long)ullBytesWritten);
    return lRc;
}

/* huff_decode() — see huffman.h. */
int huff_decode(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg)
{
    switch (pxCfg->eMethod) {
        case HUFF_M_BITWISE: return huff_decode_bitwise(pcInPath, pcOutPath, pxCfg);
        case HUFF_M_CANON:   return huff_decode_canon  (pcInPath, pcOutPath, pxCfg);
        default:             return huff_decode_lut    (pcInPath, pcOutPath, pxCfg);
    }
}