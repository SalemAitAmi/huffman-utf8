/*  huffman.h — central header (v2)
 *
 *  Alphabet : dense indices 0..nsym-1 over either raw bytes or UTF-8
 *             code points (plus byte-escape pseudo code points).
 *  Memory   : every decode table lives in .bss.  No malloc on the
 *             decode path except the I/O windows.
 *  Threads  : the LUT / tree scratch are single global instances.
 *             Make them _Thread_local (or caller-owned) for MT use.
 *  Endianness: all file I/O is little-endian.
 */
#ifndef HUFFMAN_H
#define HUFFMAN_H
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
/* ─── Compile-time budget (all of this is static storage) ─────────────── */
#ifndef HUFF_MAX_SYMBOLS
#define HUFF_MAX_SYMBOLS     4096      /* dense alphabet cap            */
#endif
/*  Hard ceiling: tree children are uint16 node indices with
 *  HUFF_NIL == 0xFFFF and the pool holds 2*HUFF_MAX_SYMBOLS nodes, so
 *  2*cap must stay below 0xFFFF.  (`nsym` in the header and
 *  huff_lut_entry_t.val are also uint16, i.e. <= 65535.)               */
#if HUFF_MAX_SYMBOLS > 32767
#  error "HUFF_MAX_SYMBOLS must be <= 32767 (uint16 tree node indices)"
#endif
#define HUFF_HASH_SIZE       (HUFF_MAX_SYMBOLS * 2)
#if (HUFF_HASH_SIZE & (HUFF_HASH_SIZE - 1)) != 0
#  error "HUFF_MAX_SYMBOLS must be a power of two (the hash masks low bits)"
#endif
#ifndef HUFF_EXT_ENTRIES
#define HUFF_EXT_ENTRIES     65536u    /* ext arena: 64Ki * 4B = 256KiB */
#endif
#define HUFF_MAX_CODE_LEN    24        /* hard ceiling, always limited  */
#define HUFF_DEFAULT_LIMIT   15
#define HUFF_MIN_HWIDTH      1
#define HUFF_MAX_HWIDTH      13        /* 8192 * 4B = 32 KiB primary    */
#define HUFF_PRIMARY_MAX     (1u << HUFF_MAX_HWIDTH)
#define HUFF_FLAT_MAX        12        /* maxlen <= this  => flat LUT   */
#define HUFF_EXT_MAX_SLOTS   256       /* per sub-table ceiling         */
#define HUFF_EXT_MAX_REPL    8         /* max 2^w / #symbols            */
#define HUFF_DEFAULT_WINSZ   (64u << 10)
/* ─── Symbol space ────────────────────────────────────────────────────── */
#define HUFF_CP_MAX          0x10FFFFu
#define HUFF_CP_ESCAPE       0x110000u /* +b : raw byte b (invalid UTF-8) */
/* ─── File format ─────────────────────────────────────────────────────── */
#define HUFF_MAGIC           0x46465548U   /* "HUFF" LE */
#define HUFF_VERSION         3             /* 3: adds HUFF_F_STORED      */
#define HUFF_F_UTF8          0x01          /* code-point alphabet        */
#define HUFF_F_STORED        0x02          /* payload is raw bytes       */
#define HUFF_F_KNOWN         (HUFF_F_UTF8 | HUFF_F_STORED)
/*  Header sans symbol table, in bytes.  The `stored` decision compares
 *  against this, so keep it in sync with huff_read_header/encode.        */
#define HUFF_HDR_FIXED       36
/* ─── Enums ───────────────────────────────────────────────────────────── */
enum { HUFF_ALPHA_AUTO = 0, HUFF_ALPHA_BYTE = 1, HUFF_ALPHA_UTF8 = 2 };
enum { HUFF_M_LUT      = 0, HUFF_M_BITWISE = 1, HUFF_M_CANON = 2 };
enum { HUFF_S_FLAT     = 0, HUFF_S_EXT     = 1, HUFF_S_CANON = 2 };
/* ─── Errors ──────────────────────────────────────────────────────────── */
#define HUFF_OK          0
#define HUFF_ERR_IO    (-1)
#define HUFF_ERR_MEM   (-2)
#define HUFF_ERR_FMT   (-3)
#define HUFF_ERR_ARG   (-4)
#define HUFF_ERR_ALPHA (-5)
#define HUFF_BS_READ   0
#define HUFF_BS_WRITE  1
#define HUFF_NIL       0xFFFFu
#define HUFF_LUT_EXT   0x01
#define HUFF_LUT_SLOW  0x02
#if defined(__GNUC__)
#  define HUFF_LIKELY(x)   __builtin_expect(!!(x), 1)
#  define HUFF_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define HUFF_LIKELY(x)   (x)
#  define HUFF_UNLIKELY(x) (x)
#endif
/* ─── Structures ──────────────────────────────────────────────────────── */
/* 16 B: index-based children (no pointers => static pool, 4/cache line) */
typedef struct {
    uint64_t freq;
    uint16_t left, right, sym, pad_;
} huff_node_t;
typedef struct {
    huff_node_t n[2 * HUFF_MAX_SYMBOLS];
    int used, root;
} huff_tree_t;
/* 8 B. `bits` is stream order: LSB = first bit emitted. */
typedef struct { uint32_t bits; uint8_t len; uint8_t pad_[3]; } huff_code_t;
/* 4 B. Loaded as one uint32 — do not grow.
 *   direct : val = dense symbol, len = code length,      flags = 0
 *   ext    : val = arena offset, len = sub-table width,  flags = EXT
 *   slow   : flags = SLOW (no bits consumed here)                      */
typedef struct { uint16_t val; uint8_t len; uint8_t flags; } huff_lut_entry_t;
/* ~300 KiB.  MUST be static/global — never a local. */
typedef struct {
    huff_lut_entry_t primary[HUFF_PRIMARY_MAX];
    huff_lut_entry_t ext[HUFF_EXT_ENTRIES];
    /* canonical (Moffat-Turpin) tables: the shared slow path */
    int32_t  first_code[HUFF_MAX_CODE_LEN + 2];
    int32_t  first_idx [HUFF_MAX_CODE_LEN + 2];
    int32_t  count     [HUFF_MAX_CODE_LEN + 2];
    uint16_t sorted[HUFF_MAX_SYMBOLS];
    int hw, maxlen, nsym, strategy;
    uint32_t n_ext, n_slow, ext_used;
    double   p_ext, p_slow;          /* Kraft-weighted probabilities */
    size_t   bytes;                  /* live table bytes             */
} huff_lut_t;
typedef struct {
    FILE    *fp;
    uint64_t buf;
    int      avail;
    uint8_t *win;
    size_t   winsz, wpos, wfill;
    int      mode, eof, err;
} huff_bs_t;
typedef struct {
    uint8_t  version, flags, strategy, hw_hint, maxlen;
    uint16_t nsym;
    uint64_t orig_bytes, n_symbols, comp_bits;
    uint32_t cp [HUFF_MAX_SYMBOLS];
    uint8_t  len[HUFF_MAX_SYMBOLS];
} huff_hdr_t;
typedef struct {
    int    hwidth;        /* 0 = take the encoder's hint  */
    int    limit;         /* max code length (0 => 24)    */
    int    alphabet;      /* HUFF_ALPHA_*                 */
    int    method;        /* HUFF_M_*                     */
    size_t winsz;
    int    verbose;
    const char *json_path;
} huff_cfg_t;
/* ─── bitstream.c ─────────────────────────────────────────────────────── */
int  huff_bs_open_read (huff_bs_t *, FILE *, size_t winsz);
int  huff_bs_open_write(huff_bs_t *, FILE *, size_t winsz);
void huff_bs_close     (huff_bs_t *);
void huff_bs_refill    (huff_bs_t *);          /* out of line  */
void huff_bs_write     (huff_bs_t *, uint64_t bits, int n);
void huff_bs_flush     (huff_bs_t *);
/*  Hot path: must be inline.  In the original these were real calls in the
 *  innermost decode loop — that alone showed up as ~5% of Ir.            */
static inline uint64_t huff_bs_peek(huff_bs_t *bs, int n)
{
    if (HUFF_UNLIKELY(bs->avail < n)) huff_bs_refill(bs);
    return bs->buf & ((1ULL << n) - 1);        /* n <= 56 */
}
static inline void huff_bs_skip(huff_bs_t *bs, int n)
{
    bs->buf >>= n;
    bs->avail -= n;                            /* may go < 0 at EOF; refill heals */
}
static inline uint64_t huff_bs_read(huff_bs_t *bs, int n)
{
    uint64_t v = huff_bs_peek(bs, n);
    huff_bs_skip(bs, n);
    return v;
}
/* ─── utf8.c ──────────────────────────────────────────────────────────── */
/* >0 = bytes consumed, 0 = truncated (need more), -1 = invalid here */
int huff_utf8_decode(const uint8_t *s, size_t avail, uint32_t *cp);
int huff_utf8_encode(uint32_t cp, uint8_t out[4]);   /* bytes written */
int huff_utf8_len   (uint32_t cp);
static inline int huff_sym_emit(int utf8, uint32_t cp, uint8_t *o)
{
    if (!utf8) { o[0] = (uint8_t)cp; return 1; }
    return huff_utf8_encode(cp, o);
}
/* ─── tree.c ──────────────────────────────────────────────────────────── */
huff_tree_t *huff_tree_scratch(void);
size_t       huff_tree_static_bytes(void);
int   huff_build_lengths (const uint64_t *freq, int n, uint8_t *len, int limit);
int   huff_limit_lengths (uint8_t *len, const uint64_t *freq, int n, int L);
void  huff_gen_canonical (const uint8_t *len, int n, huff_code_t *out);
int   huff_rebuild_tree  (const huff_code_t *codes, int n, huff_tree_t *t);
int   huff_max_code_len  (const uint8_t *len, int n);
int   huff_ceil_log2     (int n);
uint32_t huff_bit_reverse(uint32_t v, int len);
/* ─── lut.c ───────────────────────────────────────────────────────────── */
huff_lut_t *huff_lut_instance(void);
size_t      huff_lut_static_bytes(void);
int  huff_lut_build     (huff_lut_t *, const uint8_t *len,
                         const huff_code_t *codes, int nsym,
                         int hw, int force_canon);
void huff_canon_init    (huff_lut_t *, const uint8_t *len, int nsym);
int  huff_canon_decode  (const huff_lut_t *, huff_bs_t *);   /* -1 = corrupt */
/* ─── encode.c / decode.c ─────────────────────────────────────────────── */
const char *huff_strategy_name(int s);          /* bounds-checked */
int huff_encode        (const char *in, const char *out, const huff_cfg_t *);
int huff_read_header   (FILE *, huff_hdr_t *);
huff_hdr_t *huff_hdr_scratch(void);
int huff_decode        (const char *in, const char *out, const huff_cfg_t *);
int huff_decode_lut    (const char *in, const char *out, const huff_cfg_t *);
int huff_decode_bitwise(const char *in, const char *out, const huff_cfg_t *);
int huff_decode_canon  (const char *in, const char *out, const huff_cfg_t *);
#endif /* HUFFMAN_H */