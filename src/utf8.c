#include "huffman.h"
/*  Strict UTF-8:  rejects overlongs, surrogates, > U+10FFFF.
 *  Byte-escape pseudo code points (HUFF_CP_ESCAPE + b) let the UTF-8
 *  alphabet round-trip arbitrary binary data, which is what makes the
 *  external `diff` harness pass on every corpus case.                   */
int huff_utf8_decode(const uint8_t *s, size_t avail, uint32_t *cp)
{
    if (avail == 0) return 0;
    uint8_t b0 = s[0];
    if (b0 < 0x80) { *cp = b0; return 1; }           /* ASCII fast path */
    if (b0 < 0xC2) return -1;                        /* cont. byte, or C0/C1 overlong */
    int need; uint32_t v, lo, hi;
    if      (b0 < 0xE0) { need = 2; v = b0 & 0x1Fu; lo = 0x80u;    hi = 0x7FFu; }
    else if (b0 < 0xF0) { need = 3; v = b0 & 0x0Fu; lo = 0x800u;   hi = 0xFFFFu; }
    else if (b0 < 0xF5) { need = 4; v = b0 & 0x07u; lo = 0x10000u; hi = HUFF_CP_MAX; }
    else return -1;
    if (avail < (size_t)need) {
        for (size_t i = 1; i < avail; i++)
            if ((s[i] & 0xC0) != 0x80) return -1;
        return 0;                                    /* truncated: need more */
    }
    for (int i = 1; i < need; i++) {
        if ((s[i] & 0xC0) != 0x80) return -1;
        v = (v << 6) | (uint32_t)(s[i] & 0x3F);
    }
    if (v < lo || v > hi) return -1;                 /* overlong / out of range */
    if (v >= 0xD800u && v <= 0xDFFFu) return -1;     /* surrogate */
    *cp = v;
    return need;
}
int huff_utf8_len(uint32_t cp)
{
    if (cp >= HUFF_CP_ESCAPE) return 1;
    if (cp < 0x80u)    return 1;
    if (cp < 0x800u)   return 2;
    if (cp < 0x10000u) return 3;
    return 4;
}
int huff_utf8_encode(uint32_t cp, uint8_t o[4])
{
    if (cp >= HUFF_CP_ESCAPE) { o[0] = (uint8_t)(cp - HUFF_CP_ESCAPE); return 1; }
    if (cp < 0x80u)  { o[0] = (uint8_t)cp; return 1; }
    if (cp < 0x800u) {
        o[0] = (uint8_t)(0xC0u | (cp >> 6));
        o[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        o[0] = (uint8_t)(0xE0u | (cp >> 12));
        o[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        o[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    o[0] = (uint8_t)(0xF0u | (cp >> 18));
    o[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    o[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    o[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 4;
}