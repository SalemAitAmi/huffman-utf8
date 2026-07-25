/**
 * @file bitstream.c
 * @brief LSB-first bit stream reader/writer layered over a stdio I/O window.
 *
 * Bit order is **stream order**: the first bit written is bit 0 of the first
 * byte.  That matches huff_code_t::ulBits, so the encoder can OR a whole code
 * into the accumulator in one shift and the decoder can index its LUT directly
 * with a peek.  Canonical (MSB-first) comparisons reverse the window once —
 * see huff_canon_decode().
 *
 * The only heap allocation in the codec is the window allocated here.
 * Public API contracts live in huffman.h.
 */
#include "huffman.h"

/* huff_bs_open_read() — see huffman.h. */
int huff_bs_open_read(huff_bs_t *pxBs, FILE *pxFile, size_t szWindowSize)
{
    memset(pxBs, 0, sizeof *pxBs);
    pxBs->pxFile       = pxFile;
    pxBs->eMode        = HUFF_BS_READ;
    pxBs->szWindowSize = szWindowSize;
    pxBs->pucWindow    = (uint8_t *)malloc(szWindowSize);
    return pxBs->pucWindow ? HUFF_OK : HUFF_ERR_MEM;
}

/* huff_bs_open_write() — see huffman.h. */
int huff_bs_open_write(huff_bs_t *pxBs, FILE *pxFile, size_t szWindowSize)
{
    memset(pxBs, 0, sizeof *pxBs);
    pxBs->pxFile       = pxFile;
    pxBs->eMode        = HUFF_BS_WRITE;
    pxBs->szWindowSize = szWindowSize;
    pxBs->pucWindow    = (uint8_t *)malloc(szWindowSize);
    return pxBs->pucWindow ? HUFF_OK : HUFF_ERR_MEM;
}

/* huff_bs_close() — see huffman.h (note the bError-zeroing warning there). */
void huff_bs_close(huff_bs_t *pxBs)
{
    if (!pxBs) return;
    if (pxBs->eMode == HUFF_BS_WRITE) huff_bs_flush(pxBs);
    free(pxBs->pucWindow);
    memset(pxBs, 0, sizeof *pxBs);      /* no dangling window pointer */
}

/* huff_bs_refill() — see huffman.h.
 *
 * Keeping >= 56 bits resident means any peek of up to 56 bits succeeds with a
 * single (unlikely) refill check.  The negative-lBitsAvail healing below exists
 * because a decoder may over-skip at EOF; without it the next refill performed
 * a negative shift (undefined behaviour). */
void huff_bs_refill(huff_bs_t *pxBs)
{
    if (HUFF_UNLIKELY(pxBs->lBitsAvail < 0)) {
        pxBs->ullBitBuf  = 0;
        pxBs->lBitsAvail = 0;
    }

    while (pxBs->lBitsAvail <= HUFF_BS_PEEK_MAX_BITS && !pxBs->bEof) {
        if (pxBs->szWindowPos >= pxBs->szWindowFill) {          /* window drained */
            pxBs->szWindowFill = fread(pxBs->pucWindow, 1, pxBs->szWindowSize, pxBs->pxFile);
            pxBs->szWindowPos  = 0;
            if (pxBs->szWindowFill == 0) {
                pxBs->bEof = 1;
                return;
            }
        }
        /* Stream order: the new byte becomes the most-significant valid bits. */
        pxBs->ullBitBuf  |= (uint64_t)pxBs->pucWindow[pxBs->szWindowPos++] << pxBs->lBitsAvail;
        pxBs->lBitsAvail += 8;
    }
}

/**
 * @brief Hand the full window to stdio if it has no room left.
 * @param pxBs  Writer whose window is checked; on a short fwrite() the failure
 *              is recorded in huff_bs_t::bError rather than returned, keeping
 *              the hot encode loop branch-light (the caller checks bError once
 *              after flushing).
 */
static void prvSpillWindowIfFull(huff_bs_t *pxBs)
{
    if (pxBs->szWindowPos >= pxBs->szWindowSize) {
        if (fwrite(pxBs->pucWindow, 1, pxBs->szWindowPos, pxBs->pxFile) != pxBs->szWindowPos)
            pxBs->bError = 1;
        pxBs->szWindowPos = 0;
    }
}

/* huff_bs_write() — see huffman.h. */
void huff_bs_write(huff_bs_t *pxBs, uint64_t ullBits, int lNumBits)
{
    if (lNumBits <= 0) return;

    /* Mask defensively: callers pass canonical codes, but a stale high bit
     * would corrupt every later byte in the accumulator. */
    pxBs->ullBitBuf  |= (ullBits & ((1ULL << lNumBits) - 1)) << pxBs->lBitsAvail;
    pxBs->lBitsAvail += lNumBits;

    while (pxBs->lBitsAvail >= 8) {                     /* drain whole bytes */
        prvSpillWindowIfFull(pxBs);
        pxBs->pucWindow[pxBs->szWindowPos++] = (uint8_t)(pxBs->ullBitBuf & 0xFF);
        pxBs->ullBitBuf >>= 8;
        pxBs->lBitsAvail -= 8;
    }
}

/* huff_bs_flush() — see huffman.h. */
void huff_bs_flush(huff_bs_t *pxBs)
{
    if (pxBs->eMode != HUFF_BS_WRITE) return;

    if (pxBs->lBitsAvail > 0) {                         /* drain partial byte */
        prvSpillWindowIfFull(pxBs);
        pxBs->pucWindow[pxBs->szWindowPos++] = (uint8_t)(pxBs->ullBitBuf & 0xFF);
        pxBs->ullBitBuf  = 0;
        pxBs->lBitsAvail = 0;
    }

    if (pxBs->szWindowPos > 0) {                        /* hand over the tail */
        if (fwrite(pxBs->pucWindow, 1, pxBs->szWindowPos, pxBs->pxFile) != pxBs->szWindowPos)
            pxBs->bError = 1;
        pxBs->szWindowPos = 0;
    }
}