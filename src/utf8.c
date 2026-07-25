/**
 * @file utf8.c
 * @brief Strict UTF-8 decode/encode plus byte-escape pseudo code points.
 *
 * "Strict" means the decoder rejects overlong encodings, UTF-16 surrogates
 * (U+D800..U+DFFF) and anything above U+10FFFF.  Rejected bytes are not an
 * error for the codec: encode.c maps each one to the pseudo code point
 * `HUFF_CP_ESCAPE + b`, which is what lets the UTF-8 alphabet round-trip
 * arbitrary binary data — and why the external `diff` harness passes on every
 * corpus case, including `worst-case/invalid-utf8.bin`.
 *
 * Public API contracts live in huffman.h.
 */
#include "huffman.h"

/** @brief Mask isolating the tag bits of a UTF-8 continuation byte. */
#define HUFF_UTF8_CONT_MASK 0xC0u
/** @brief Tag value a continuation byte must carry (10xxxxxx). */
#define HUFF_UTF8_CONT_TAG  0x80u
/** @brief Payload bits carried by one continuation byte. */
#define HUFF_UTF8_CONT_BITS 6
/** @brief Payload mask of one continuation byte. */
#define HUFF_UTF8_CONT_DATA 0x3Fu

/* huff_utf8_decode() — see huffman.h. */
int huff_utf8_decode(const uint8_t *pucSrc, size_t szAvail, uint32_t *pulCodePoint)
{
    if (szAvail == 0) return 0;

    uint8_t ucLead = pucSrc[0];
    if (ucLead < 0x80) { *pulCodePoint = ucLead; return 1; }    /* ASCII fast path */
    if (ucLead < 0xC2) return -1;   /* stray continuation byte, or C0/C1 overlong */

    /* The lead byte decides the length and the legal scalar range for that
     * length; checking the range afterwards is what rejects overlongs. */
    int lSeqLen; uint32_t ulAccum, ulRangeLo, ulRangeHi;
    if      (ucLead < 0xE0) { lSeqLen = 2; ulAccum = ucLead & 0x1Fu; ulRangeLo = 0x80u;    ulRangeHi = 0x7FFu; }
    else if (ucLead < 0xF0) { lSeqLen = 3; ulAccum = ucLead & 0x0Fu; ulRangeLo = 0x800u;   ulRangeHi = 0xFFFFu; }
    else if (ucLead < 0xF5) { lSeqLen = 4; ulAccum = ucLead & 0x07u; ulRangeLo = 0x10000u; ulRangeHi = HUFF_CP_MAX; }
    else return -1;                                 /* F5..FF: beyond U+10FFFF */

    if (szAvail < (size_t)lSeqLen) {
        /* Only report "truncated" if what we CAN see is still a valid prefix;
         * otherwise it is garbage and must be escaped now, not carried. */
        for (size_t szIdx = 1; szIdx < szAvail; szIdx++)
            if ((pucSrc[szIdx] & HUFF_UTF8_CONT_MASK) != HUFF_UTF8_CONT_TAG) return -1;
        return 0;
    }

    for (int lIdx = 1; lIdx < lSeqLen; lIdx++) {
        if ((pucSrc[lIdx] & HUFF_UTF8_CONT_MASK) != HUFF_UTF8_CONT_TAG) return -1;
        ulAccum = (ulAccum << HUFF_UTF8_CONT_BITS) |
                  (uint32_t)(pucSrc[lIdx] & HUFF_UTF8_CONT_DATA);
    }

    if (ulAccum < ulRangeLo || ulAccum > ulRangeHi) return -1;   /* overlong / out of range */
    if (ulAccum >= 0xD800u && ulAccum <= 0xDFFFu)  return -1;    /* surrogate: not a scalar */

    *pulCodePoint = ulAccum;
    return lSeqLen;
}

/* huff_utf8_len() — see huffman.h. */
int huff_utf8_len(uint32_t ulCodePoint)
{
    if (ulCodePoint >= HUFF_CP_ESCAPE) return 1;    /* escape: the raw byte */
    if (ulCodePoint < 0x80u)    return 1;
    if (ulCodePoint < 0x800u)   return 2;
    if (ulCodePoint < 0x10000u) return 3;
    return 4;
}

/* huff_utf8_encode() — see huffman.h. */
int huff_utf8_encode(uint32_t ulCodePoint, uint8_t pucOut[4])
{
    /* Escapes reproduce the original byte verbatim: this is the inverse of
     * the `lUsed <= 0` branch in encode.c's scanners. */
    if (ulCodePoint >= HUFF_CP_ESCAPE) {
        pucOut[0] = (uint8_t)(ulCodePoint - HUFF_CP_ESCAPE);
        return 1;
    }
    if (ulCodePoint < 0x80u) { pucOut[0] = (uint8_t)ulCodePoint; return 1; }

    if (ulCodePoint < 0x800u) {
        pucOut[0] = (uint8_t)(0xC0u | (ulCodePoint >> 6));
        pucOut[1] = (uint8_t)(HUFF_UTF8_CONT_TAG | (ulCodePoint & HUFF_UTF8_CONT_DATA));
        return 2;
    }
    if (ulCodePoint < 0x10000u) {
        pucOut[0] = (uint8_t)(0xE0u | (ulCodePoint >> 12));
        pucOut[1] = (uint8_t)(HUFF_UTF8_CONT_TAG | ((ulCodePoint >> 6) & HUFF_UTF8_CONT_DATA));
        pucOut[2] = (uint8_t)(HUFF_UTF8_CONT_TAG | (ulCodePoint & HUFF_UTF8_CONT_DATA));
        return 3;
    }
    pucOut[0] = (uint8_t)(0xF0u | (ulCodePoint >> 18));
    pucOut[1] = (uint8_t)(HUFF_UTF8_CONT_TAG | ((ulCodePoint >> 12) & HUFF_UTF8_CONT_DATA));
    pucOut[2] = (uint8_t)(HUFF_UTF8_CONT_TAG | ((ulCodePoint >> 6)  & HUFF_UTF8_CONT_DATA));
    pucOut[3] = (uint8_t)(HUFF_UTF8_CONT_TAG | (ulCodePoint & HUFF_UTF8_CONT_DATA));
    return 4;
}