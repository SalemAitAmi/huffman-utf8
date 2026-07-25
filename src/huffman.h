/**
 * @file huffman.h
 * @brief Central header: compile-time budgets, file format, types, and the
 *        complete public API contract.
 *
 * Every public function is documented here, at its declaration; the source
 * files carry only implementation commentary and documentation for their
 * file-private (`prv`) helpers.
 *
 * @section arch Architecture
 *  - **Alphabet**: dense indices `0..nsym-1` over either raw bytes or UTF-8
 *    code points (plus byte-escape pseudo code points, @ref HUFF_CP_ESCAPE).
 *  - **Memory**: every decode table lives in `.bss`.  The only `malloc` on the
 *    encode/decode paths is the I/O window.
 *  - **Threads**: the LUT / tree / header scratch are single global instances.
 *    Make them `_Thread_local` (or caller-owned) for multi-threaded use.
 *  - **Endianness**: all file I/O is little-endian, independent of the host.
 *
 * @section naming Naming legend (FreeRTOS-inspired: scope + type + name)
 *  Type prefixes:
 *    - `c`   char (text)                 - `uc`  uint8_t / unsigned char
 *    - `s`   int16_t                     - `us`  uint16_t
 *    - `l`   int / int32_t               - `ul`  uint32_t / unsigned
 *    - `ll`  int64_t                     - `ull` uint64_t
 *    - `sz`  size_t                      - `d`   double
 *    - `b`   boolean-valued int (0/1)
 *    - `e`   int holding an enum constant (HUFF_M_*, HUFF_S_*, HUFF_ALPHA_*,
 *            HUFF_BS_*)
 *    - `x`   struct / typedef'd aggregate (huff_bs_t, FILE, ...)
 *  Modifier prefixes (prepended to the type prefix):
 *    - `p`   pointer to (`pucWindow`, `pxLut`, `pcInPath`)
 *    - `pp`  pointer to pointer        - `a`  array of (only where it matters)
 *  Scope prefixes:
 *    - (none) local, parameter, or struct member
 *    - `g_`   file-scope static storage (module global, .bss)
 *    - `HUFF_` macro / compile-time constant (ALL_CAPS)
 *  Functions:
 *    - `huff_` public API, snake_case      - `prv` file-private static helper,
 *                                            prvUpperCamelCase
 */
#ifndef HUFFMAN_H
#define HUFFMAN_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

/* ─── Compile-time budget (all of this is static storage) ─────────────── */

/**
 * @brief Dense alphabet cap: the maximum number of distinct symbols (bytes or
 *        code points) a single stream may carry.
 * @note Override with `-DHUFF_MAX_SYMBOLS=N` (`make SYMS=N`).  The value must
 *       be a **power of two** (the code-point hash masks low bits) and
 *       **<= 32767** (tree children are uint16 node indices with
 *       @ref HUFF_NIL == 0xFFFF over a pool of `2 * HUFF_MAX_SYMBOLS` nodes).
 *       It drives the size of nearly every `.bss` table in the project:
 *       4096 => ~600 KiB total (Latin/Cyrillic/logs/JSON), 16384 => ~1.3 MiB
 *       (CJK wiki dumps / subtitles).
 */
#ifndef HUFF_MAX_SYMBOLS
#define HUFF_MAX_SYMBOLS     4096
#endif

#if HUFF_MAX_SYMBOLS > 32767
#  error "HUFF_MAX_SYMBOLS must be <= 32767 (uint16 tree node indices)"
#endif

/**
 * @brief Slot count of the encoder's code-point hash table.
 * @note Collision strategy: **open addressing with linear probing** — on a
 *       collision the probe advances one slot at a time and wraps by masking
 *       the low bits (`(slot + 1) & (HUFF_HASH_SIZE - 1)`), which is why the
 *       size must be a power of two.  Keys are avalanche-mixed (lowbias32)
 *       *before* masking so low-bit clustering in code points cannot degrade
 *       the probe sequence.  Sized at 2x the alphabet cap, the load factor
 *       never exceeds 0.5, bounding expected probe length.  Entries are never
 *       deleted, so no tombstones are needed and lookups of present keys
 *       (pass 2) always terminate on a hit.
 */
#define HUFF_HASH_SIZE       (HUFF_MAX_SYMBOLS * 2)

#if (HUFF_HASH_SIZE & (HUFF_HASH_SIZE - 1)) != 0
#  error "HUFF_MAX_SYMBOLS must be a power of two (the hash masks low bits)"
#endif

/**
 * @brief Entries in the extension sub-table arena (64Ki * 4 B = 256 KiB).
 * @note Also the reason an EXT primary entry can store an *absolute* arena
 *       offset in a uint16: the arena never exceeds 65536 entries.
 */
#ifndef HUFF_EXT_ENTRIES
#define HUFF_EXT_ENTRIES     65536u
#endif

#define HUFF_MAX_CODE_LEN    24        /**< Hard ceiling; lengths are always limited. */
#define HUFF_DEFAULT_LIMIT   15        /**< CLI default for `--limit`.                */
#define HUFF_MIN_HWIDTH      1         /**< Smallest legal LUT root width.            */
#define HUFF_MAX_HWIDTH      13        /**< Largest: 8192 * 4 B = 32 KiB primary.     */
#define HUFF_PRIMARY_MAX     (1u << HUFF_MAX_HWIDTH)  /**< Primary table slot count.  */
#define HUFF_FLAT_MAX        12        /**< maxlen <= this => one flat LUT, no ext.   */
#define HUFF_EXT_MAX_SLOTS   256       /**< Per sub-table slot ceiling.               */
#define HUFF_EXT_MAX_REPL    8         /**< Max tolerated 2^w / #symbols bloat.       */
#define HUFF_DEFAULT_WINSZ   (64u << 10) /**< Default I/O window, bytes.              */

/**
 * @brief Lower bound of the encoder's hwidth cost search.
 * @note Below this the primary table is too small for the extension machinery
 *       to ever pay for itself, so the search does not bother.
 */
#define HUFF_HWIDTH_SEARCH_MIN 6

/* ─── Symbol space ────────────────────────────────────────────────────── */
#define HUFF_CP_MAX          0x10FFFFu /**< Highest Unicode scalar value.             */

/**
 * @brief Byte-escape base: `HUFF_CP_ESCAPE + b` is the pseudo code point for
 *        raw byte `b` that failed strict UTF-8 validation.
 * @note This is what lets the UTF-8 alphabet round-trip arbitrary binary data.
 */
#define HUFF_CP_ESCAPE       0x110000u
#define HUFF_ASCII_LIMIT     128u      /**< Code points below this use the fast lane. */

/* ─── File format (all fields little-endian) ──────────────────────────── */
#define HUFF_MAGIC           0x46465548U   /**< "HUFF" read back as LE uint32.        */
#define HUFF_VERSION         3             /**< 3: adds HUFF_F_STORED.                */
#define HUFF_F_UTF8          0x01          /**< Payload uses the code-point alphabet. */
#define HUFF_F_STORED        0x02          /**< Payload is raw bytes (no coding).     */
#define HUFF_F_KNOWN         (HUFF_F_UTF8 | HUFF_F_STORED) /**< Any other bit is fatal. */

/**
 * @brief Header size excluding the symbol table, in bytes
 *        (4 magic + 1 version + 1 flags + 1 strategy + 1 hw_hint + 1 maxlen +
 *         1 reserved + 2 nsym + 8 orig_bytes + 8 n_symbols + 8 comp_bits).
 * @note The `stored` decision compares against this, so keep it in sync with
 *       huff_read_header() and the header writer in encode.c.
 */
#define HUFF_HDR_FIXED       36

/* ─── Varint (symbol-table code-point deltas) ─────────────────────────── */
#define HUFF_VARINT_PAYLOAD_MASK 0x7Fu /**< Low 7 bits of a varint byte are payload. */
#define HUFF_VARINT_CONT_FLAG    0x80u /**< High bit set => another byte follows.    */
#define HUFF_VARINT_PAYLOAD_BITS 7     /**< Payload bits per varint byte.            */
#define HUFF_VARINT_MAX_BYTES    5     /**< ceil(32/7): enough for any uint32.       */

/* ─── Enums ───────────────────────────────────────────────────────────── */

/**
 * @brief Alphabet selection (huff_cfg_t::eAlphabet, CLI `--alphabet`).
 */
enum {
    HUFF_ALPHA_AUTO = 0, /**< Measure both catalogues (exact header cost +
                              order-0 entropy) and pick the cheaper; requires
                              at least one multi-byte sequence before choosing
                              UTF-8.  Falls back to BYTE on alphabet overflow. */
    HUFF_ALPHA_BYTE = 1, /**< Raw byte alphabet: at most 256 symbols, always
                              representable.                                   */
    HUFF_ALPHA_UTF8 = 2  /**< Code-point alphabet; more than HUFF_MAX_SYMBOLS
                              distinct code points is a hard HUFF_ERR_ALPHA.   */
};

/**
 * @brief Decoder selection (huff_cfg_t::eMethod, CLI `--method`).
 */
enum {
    HUFF_M_LUT     = 0, /**< Primary LUT + extension sub-tables + canonical
                             fallback.  The default and fastest path.          */
    HUFF_M_BITWISE = 1, /**< Explicit tree walk, one bit at a time.  Slow by
                             design: the independent oracle the harness
                             cross-checks the table decoders against.          */
    HUFF_M_CANON   = 2  /**< Canonical (Moffat-Turpin) decode only, no LUT.    */
};

/**
 * @brief Table strategy recorded in the stream header (advisory) and chosen
 *        by the LUT builder (authoritative for a given build).
 */
enum {
    HUFF_S_FLAT  = 0, /**< Every code fits the primary table: direct hits only. */
    HUFF_S_EXT   = 1, /**< Some prefixes need sub-tables or the slow path.      */
    HUFF_S_CANON = 2  /**< No LUT at all; every symbol decodes canonically.     */
};

/* ─── Errors (mapped to distinct exit codes by main.c) ────────────────── */
#define HUFF_OK          0      /**< Success.                                     */
#define HUFF_ERR_IO    (-1)     /**< open/read/write failure, truncated stream.   */
#define HUFF_ERR_MEM   (-2)     /**< I/O window allocation failed.                */
#define HUFF_ERR_FMT   (-3)     /**< Bad magic/version/flags/lengths, corruption. */
#define HUFF_ERR_ARG   (-4)     /**< Reserved for argument validation.            */
#define HUFF_ERR_ALPHA (-5)     /**< > HUFF_MAX_SYMBOLS distinct code points.     */

#define HUFF_BS_READ   0        /**< huff_bs_t::eMode: stream opened for reading. */
#define HUFF_BS_WRITE  1        /**< huff_bs_t::eMode: stream opened for writing. */

#define HUFF_NIL       0xFFFFu  /**< "no child" sentinel for uint16 node indices. */

#define HUFF_LUT_EXT   0x01     /**< huff_lut_entry_t::ucFlags: entry points at a
                                     sub-table in the extension arena.            */
#define HUFF_LUT_SLOW  0x02     /**< huff_lut_entry_t::ucFlags: no bits consumed
                                     here; caller runs huff_canon_decode().       */

/**
 * @brief Widest peek the bit accumulator can guarantee.
 * @note huff_bs_refill() tops the 64-bit buffer up to >= 56 valid bits, so any
 *       single peek of up to 56 bits succeeds without a second refill.
 */
#define HUFF_BS_PEEK_MAX_BITS 56

/**
 * @def HUFF_LIKELY(x)
 * @brief Branch-prediction hint: the condition is expected to be true on the
 *        hot path (e.g. a direct LUT hit).
 * @param x Scalar condition expression; evaluated exactly once.
 * @return The truth value of @p x (normalised to 0/1), unchanged in meaning.
 * @note Expands to `__builtin_expect` under GCC/Clang and to a plain
 *       parenthesised expression elsewhere — semantics are identical either
 *       way; only codegen layout differs.
 */
/**
 * @def HUFF_UNLIKELY(x)
 * @brief Branch-prediction hint: the condition is expected to be false on the
 *        hot path (e.g. "accumulator needs a refill").
 * @param x Scalar condition expression; evaluated exactly once.
 * @return The truth value of @p x (normalised to 0/1), unchanged in meaning.
 * @note Expands to `__builtin_expect` under GCC/Clang and to a plain
 *       parenthesised expression elsewhere — semantics are identical either
 *       way; only codegen layout differs.
 */
#if defined(__GNUC__)
#  define HUFF_LIKELY(x)   __builtin_expect(!!(x), 1)
#  define HUFF_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define HUFF_LIKELY(x)   (x)
#  define HUFF_UNLIKELY(x) (x)
#endif

/* ─── Structures ──────────────────────────────────────────────────────── */

/**
 * @brief One Huffman tree node, 16 bytes, children stored as *indices*.
 *
 * Index-based children (no pointers) are what allow the whole pool to live in
 * static storage and keep four nodes per cache line.
 */
typedef struct {
    uint64_t ullFreq;        /**< Leaf frequency, or the sum for an internal node. */
    uint16_t usLeftChild;    /**< Index into huff_tree_t::xNodePool, or HUFF_NIL.  */
    uint16_t usRightChild;   /**< Index into huff_tree_t::xNodePool, or HUFF_NIL.  */
    uint16_t usSymbolIndex;  /**< Dense alphabet index (leaves only).              */
    uint16_t usPadding;      /**< Explicit pad: keeps sizeof == 16 everywhere.     */
} huff_node_t;

/**
 * @brief Static node pool for both tree construction and tree rebuild.
 *
 * A Huffman tree over n leaves has at most 2n-1 nodes; the rebuild path can
 * allocate one extra root, hence the 2*HUFF_MAX_SYMBOLS pool.
 */
typedef struct {
    huff_node_t xNodePool[2 * HUFF_MAX_SYMBOLS]; /**< Bump-allocated node arena.   */
    int lNodesUsed;                              /**< Bump pointer / node count.   */
    int lRootIndex;                              /**< Index of the root node.      */
} huff_tree_t;

/**
 * @brief A canonical code, 8 bytes.
 * @note ::ulBits is in **stream order**: bit 0 is the first bit emitted.
 *       Canonical (MSB-first) comparisons must reverse it — see
 *       huff_bit_reverse().
 */
typedef struct {
    uint32_t ulBits;       /**< Code bits, LSB = first bit on the wire.  */
    uint8_t  ucLength;     /**< Code length in bits (0 = unused symbol). */
    uint8_t  ucPadding[3]; /**< Explicit pad to 8 bytes.                 */
} huff_code_t;

/**
 * @brief One decode-table slot, exactly 4 bytes — loaded as a single uint32.
 *
 * Three encodings, discriminated by ::ucFlags:
 *  - direct (`ucFlags == 0`)    : usValue = dense symbol index,
 *                                 ucLength = code length to consume.
 *  - extension (`HUFF_LUT_EXT`) : usValue = absolute offset into
 *                                 huff_lut_t::xExt, ucLength = sub-table
 *                                 width; `hw` bits are consumed first.
 *  - slow (`HUFF_LUT_SLOW`)     : nothing consumed here; the caller runs
 *                                 huff_canon_decode().
 * @warning Do not grow this struct: the hot loop depends on the 4-byte load.
 */
typedef struct {
    uint16_t usValue;  /**< Symbol index, or arena offset for EXT entries. */
    uint8_t  ucLength; /**< Bits to consume, or sub-table width for EXT.   */
    uint8_t  ucFlags;  /**< 0 | HUFF_LUT_EXT | HUFF_LUT_SLOW.              */
} huff_lut_entry_t;

/**
 * @brief The complete decode-table set (~300 KiB).
 *
 * @warning MUST be static/global — never a local.  Obtain it via
 *          huff_lut_instance().
 *
 * The canonical (Moffat-Turpin) tables serve two purposes: the fallback for
 * sparse/long prefixes, and the overflow valve when the extension arena is
 * full.  That is what makes huff_lut_build() infallible.
 */
typedef struct {
    huff_lut_entry_t xPrimary[HUFF_PRIMARY_MAX]; /**< Root table, 1<<lHWidth used. */
    huff_lut_entry_t xExt[HUFF_EXT_ENTRIES];     /**< Bump-allocated sub-tables.   */

    /* Canonical (Moffat-Turpin) tables: the shared slow path. */
    int32_t  lFirstCode[HUFF_MAX_CODE_LEN + 2]; /**< First MSB-first code of length l. */
    int32_t  lFirstIndex[HUFF_MAX_CODE_LEN + 2];/**< First usSortedSymbols[] slot of l.*/
    int32_t  lCount[HUFF_MAX_CODE_LEN + 2];     /**< Number of symbols of length l.    */
    uint16_t usSortedSymbols[HUFF_MAX_SYMBOLS]; /**< Symbols ordered by (len, index).  */

    int lHWidth;               /**< Primary table width in bits.              */
    int lMaxLen;               /**< Longest code length present.              */
    int lNumSymbols;           /**< Dense alphabet size.                      */
    int eStrategy;             /**< HUFF_S_* actually used by this build.     */

    uint32_t ulNumExtTables;   /**< Prefixes served by a sub-table.           */
    uint32_t ulNumSlowPrefixes;/**< Prefixes routed to the canonical path.    */
    uint32_t ulExtEntriesUsed; /**< Arena high-water mark, in entries.        */

    double dProbExt;           /**< Kraft-weighted P(prefix is EXT).          */
    double dProbSlow;          /**< Kraft-weighted P(prefix is SLOW).         */
    size_t szLiveBytes;        /**< Bytes of table actually in use.           */
} huff_lut_t;

/**
 * @brief LSB-first bit stream over a buffered stdio window.
 *
 * Reading: ::ullBitBuf holds up to 64 bits; bit 0 is the next bit.  Writing:
 * bits accumulate at ::lBitsAvail and whole bytes drain into ::pucWindow.
 */
typedef struct {
    FILE    *pxFile;        /**< Backing stream (not owned).                     */
    uint64_t ullBitBuf;     /**< Bit accumulator; bit 0 = next/oldest bit.       */
    int      lBitsAvail;    /**< Valid bits in ullBitBuf.  May go < 0 at EOF
                                 after an over-skip; huff_bs_refill() heals it.  */
    uint8_t *pucWindow;     /**< I/O window (malloc'd; the only heap use).       */
    size_t   szWindowSize;  /**< Window capacity in bytes.                       */
    size_t   szWindowPos;   /**< Read cursor / write fill level.                 */
    size_t   szWindowFill;  /**< Bytes valid in the window (read mode).          */
    int      eMode;         /**< HUFF_BS_READ or HUFF_BS_WRITE.                  */
    int      bEof;          /**< Backing stream exhausted (read mode).           */
    int      bError;        /**< A short fwrite() happened (write mode).         */
} huff_bs_t;

/**
 * @brief Parsed stream header plus the decoded symbol table.
 * @note ~20 KiB at SYMS=4096 — obtain it via huff_hdr_scratch(), do not stack it.
 */
typedef struct {
    uint8_t  ucVersion;      /**< Must equal HUFF_VERSION.                       */
    uint8_t  ucFlags;        /**< HUFF_F_* bitmap; unknown bits are fatal.       */
    uint8_t  ucStrategy;     /**< HUFF_S_* hint from the encoder (advisory).     */
    uint8_t  ucHWidthHint;   /**< Encoder's preferred LUT width (advisory).      */
    uint8_t  ucMaxLen;       /**< Longest code length in the table.              */
    uint16_t usNumSymbols;   /**< Symbol-table entries (0 when STORED).          */
    uint64_t ullOrigBytes;   /**< Decoded size in bytes.                         */
    uint64_t ullSymbolCount; /**< Symbols emitted (== ullOrigBytes in byte mode).*/
    uint64_t ullCompressedBits; /**< Payload length in bits.                     */
    uint32_t ulCodePoint[HUFF_MAX_SYMBOLS]; /**< Dense index -> code point/byte. */
    uint8_t  ucCodeLen[HUFF_MAX_SYMBOLS];   /**< Dense index -> code length.     */
} huff_hdr_t;

/**
 * @brief Run configuration, filled from argv by main.c.
 */
typedef struct {
    int    lHWidth;      /**< Decoder LUT width; 0 = obey the header hint.  */
    int    lLimit;       /**< Max code length; 0 => HUFF_MAX_CODE_LEN.      */
    int    eAlphabet;    /**< HUFF_ALPHA_*.                                 */
    int    eMethod;      /**< HUFF_M_*.                                     */
    size_t szWindowSize; /**< I/O window bytes; 0 => HUFF_DEFAULT_WINSZ.    */
    int    bVerbose;     /**< Emit stats on stderr.                         */
    const char *pcJsonPath; /**< Optional JSON dump destination.            */
} huff_cfg_t;

/* ═══ bitstream.c ══════════════════════════════════════════════════════ */

/**
 * @brief Initialise @p pxBs as a reader over @p pxFile and allocate its window.
 * @param pxBs          Stream object to initialise; fully overwritten.
 * @param pxFile        Backing stream, already open for reading.  Not owned:
 *                      the caller closes it.
 * @param szWindowSize  I/O window size to allocate, in bytes.
 * @retval HUFF_OK      Ready to read.
 * @retval HUFF_ERR_MEM Window allocation failed; @p pxBs is safe to abandon.
 */
int huff_bs_open_read(huff_bs_t *pxBs, FILE *pxFile, size_t szWindowSize);

/**
 * @brief Initialise @p pxBs as a writer over @p pxFile and allocate its window.
 * @param pxBs          Stream object to initialise; fully overwritten.
 * @param pxFile        Backing stream, already open for writing.  Not owned:
 *                      the caller closes it (and must check `fclose()`).
 * @param szWindowSize  I/O window size to allocate, in bytes.
 * @retval HUFF_OK      Ready to write.
 * @retval HUFF_ERR_MEM Window allocation failed; @p pxBs is safe to abandon.
 */
int huff_bs_open_write(huff_bs_t *pxBs, FILE *pxFile, size_t szWindowSize);

/**
 * @brief Flush (write mode), free the window, and zero the whole object.
 * @param pxBs  Stream to close; NULL is a no-op.  The backing `FILE *` is
 *              **not** closed — the caller owns it.
 * @warning Zeroing includes huff_bs_t::bError.  A writer that needs to detect
 *          short writes must either sample `bError` *before* calling this, or
 *          call huff_bs_flush() first, read `bError`, and only then close
 *          (see huff_encode() for the canonical pattern).
 */
void huff_bs_close(huff_bs_t *pxBs);

/**
 * @brief Top the read accumulator up to >= HUFF_BS_PEEK_MAX_BITS valid bits.
 * @param pxBs  Reader to refill.  Also heals a negative huff_bs_t::lBitsAvail
 *              (a decoder over-skipping at EOF), which would otherwise cause a
 *              negative-shift UB on the next refill.  Past EOF the accumulator
 *              simply reads as zero bits.
 */
void huff_bs_refill(huff_bs_t *pxBs);

/**
 * @brief Append the low @p lNumBits bits of @p ullBits to the stream.
 * @param pxBs      Writer.
 * @param ullBits   Value whose low @p lNumBits bits are emitted, LSB first.
 *                  Higher bits are masked off defensively.
 * @param lNumBits  Number of bits to emit, 0..56.  Values <= 0 are a no-op
 *                  (unused symbols have length 0).
 */
void huff_bs_write(huff_bs_t *pxBs, uint64_t ullBits, int lNumBits);

/**
 * @brief Zero-pad the trailing partial byte and push the window to stdio.
 * @param pxBs  Writer to flush; a no-op on a reader.  Padding bits are
 *              harmless: decoders stop after huff_hdr_t::ullSymbolCount
 *              symbols, never at an end marker.  Idempotent: flushing an
 *              already-flushed stream does nothing.
 */
void huff_bs_flush(huff_bs_t *pxBs);

/**
 * @brief Look at the next @p lNumBits bits without consuming them.
 * @param pxBs      Reader.
 * @param lNumBits  Number of bits to expose, 1..HUFF_BS_PEEK_MAX_BITS.
 * @return The bits, LSB = next bit on the wire.  Past EOF the buffer reads as
 *         zero bits.
 * @note Must stay inline: in the original build these were real calls in the
 *       innermost decode loop and that alone showed up as ~5% of Ir.
 */
static inline uint64_t huff_bs_peek(huff_bs_t *pxBs, int lNumBits)
{
    if (HUFF_UNLIKELY(pxBs->lBitsAvail < lNumBits)) huff_bs_refill(pxBs);
    return pxBs->ullBitBuf & ((1ULL << lNumBits) - 1);   /* lNumBits <= 56 */
}

/**
 * @brief Consume @p lNumBits bits previously exposed by huff_bs_peek().
 * @param pxBs      Reader.
 * @param lNumBits  Number of bits to discard, 0..HUFF_BS_PEEK_MAX_BITS.
 * @note huff_bs_t::lBitsAvail may go negative when a decoder over-skips at
 *       EOF; the next huff_bs_refill() detects and heals that state.
 */
static inline void huff_bs_skip(huff_bs_t *pxBs, int lNumBits)
{
    pxBs->ullBitBuf >>= lNumBits;
    pxBs->lBitsAvail -= lNumBits;
}

/**
 * @brief Read and consume @p lNumBits bits (peek + skip).
 * @param pxBs      Reader.
 * @param lNumBits  Number of bits to read, 1..HUFF_BS_PEEK_MAX_BITS.
 * @return The bits, LSB = first bit read.  Past EOF reads as zero bits.
 */
static inline uint64_t huff_bs_read(huff_bs_t *pxBs, int lNumBits)
{
    uint64_t ullValue = huff_bs_peek(pxBs, lNumBits);
    huff_bs_skip(pxBs, lNumBits);
    return ullValue;
}

/* ═══ utf8.c ═══════════════════════════════════════════════════════════ */

/**
 * @brief Strictly decode one UTF-8 code point from @p pucSrc.
 *
 * Rejects overlong encodings, UTF-16 surrogates (U+D800..U+DFFF) and values
 * above U+10FFFF.
 *
 * @param pucSrc        Bytes to decode from.
 * @param szAvail       Number of readable bytes at @p pucSrc.
 * @param pulCodePoint  [out] Decoded scalar value; written only on a positive
 *                      return.
 * @retval >0  Bytes consumed (1..4).
 * @retval 0   Truncated: a valid prefix, but more input is needed.  The caller
 *             must carry the tail into the next window (see encode.c).
 * @retval -1  Invalid at this position: the caller should escape exactly one
 *             byte (@ref HUFF_CP_ESCAPE) and resynchronise at the next one.
 */
int huff_utf8_decode(const uint8_t *pucSrc, size_t szAvail, uint32_t *pulCodePoint);

/**
 * @brief Encode @p ulCodePoint as UTF-8 (or as its escaped raw byte).
 * @param ulCodePoint  Unicode scalar value, or `HUFF_CP_ESCAPE + b` to emit
 *                     raw byte `b` verbatim.
 * @param pucOut       Destination buffer; must hold at least 4 bytes.
 * @return Bytes written (1..4); always matches huff_utf8_len(@p ulCodePoint).
 */
int huff_utf8_encode(uint32_t ulCodePoint, uint8_t pucOut[4]);

/**
 * @brief Encoded length of @p ulCodePoint without encoding it.
 * @param ulCodePoint  Unicode scalar value, or a HUFF_CP_ESCAPE pseudo code
 *                     point (escapes are always 1 byte).
 * @return Length in bytes, 1..4.
 */
int huff_utf8_len(uint32_t ulCodePoint);

/**
 * @brief Emit one decoded symbol as output bytes.
 * @param bUtf8        Non-zero: @p ulCodePoint is a code point, emit UTF-8.
 *                     Zero: @p ulCodePoint is a raw byte value, emit it as-is.
 * @param ulCodePoint  The symbol to emit (code point, escape, or byte value).
 * @param pucOut       Destination; must have room for up to 4 bytes.
 * @return Bytes written (1..4).
 */
static inline int huff_sym_emit(int bUtf8, uint32_t ulCodePoint, uint8_t *pucOut)
{
    if (!bUtf8) { pucOut[0] = (uint8_t)ulCodePoint; return 1; }
    return huff_utf8_encode(ulCodePoint, pucOut);
}

/* ═══ tree.c ═══════════════════════════════════════════════════════════ */

/**
 * @brief Access the shared tree scratch instance.
 * @return Pointer to the single, file-scope huff_tree_t (~128 KiB `.bss`).
 * @note One instance per process: not thread-safe, and any call that builds a
 *       tree overwrites the previous contents.
 */
huff_tree_t *huff_tree_scratch(void);

/**
 * @brief Static footprint of this module's scratch storage.
 * @return Total bytes of `.bss` owned by tree.c (node pool, heap, depth and
 *         order arrays); reported by `info` and `bench`.
 */
size_t huff_tree_static_bytes(void);

/**
 * @brief Build Huffman code lengths for @p lNumSymbols frequencies, limited
 *        to at most @p lLimit bits.
 * @param pullFreq     Frequency per dense symbol index.  encode.c never
 *                     passes zero entries (the table is the observed set).
 * @param lNumSymbols  Alphabet size.  0 is a no-op; 1 yields a single 1-bit
 *                     code; > HUFF_MAX_SYMBOLS is rejected.
 * @param pucLen       [out] Code length per symbol; fully overwritten.
 * @param lLimit       Maximum code length.  <= 0 or > HUFF_MAX_CODE_LEN
 *                     clamps to HUFF_MAX_CODE_LEN.
 * @retval HUFF_OK        Lengths form a complete code within the limit.
 * @retval HUFF_ERR_ALPHA @p lNumSymbols exceeds HUFF_MAX_SYMBOLS.
 * @retval HUFF_ERR_FMT   Kraft repair failed to reach equality (should not
 *                        happen for valid inputs).
 * @note Ties in the merge heap break on node index, making the output — and
 *       therefore the whole .huf file — reproducible across runs.
 */
int huff_build_lengths(const uint64_t *pullFreq, int lNumSymbols,
                       uint8_t *pucLen, int lLimit);

/**
 * @brief Force every code length to <= @p lLimit while keeping the code
 *        complete (Kraft sum exactly 1).
 *
 * Algorithm: clamp to L; while over budget, lengthen the least-frequent
 * symbols; while under budget, shorten the most-frequent symbols that fit.
 * Within ~0.1% of package-merge on real corpora.
 *
 * @param pucLen       [in,out] Code lengths to repair, one per symbol.
 * @param pullFreq     Frequency per dense symbol index (ranking only).
 * @param lNumSymbols  Alphabet size; <= 1 returns immediately (a single
 *                     symbol gets length 1).
 * @param lLimit       Requested ceiling; raised to ceil(log2 n) if impossible,
 *                     lowered to HUFF_MAX_CODE_LEN if larger.
 * @retval HUFF_OK      Kraft sum == 2^L: the lengths are a complete code.
 * @retval HUFF_ERR_FMT Equality could not be reached.
 */
int huff_limit_lengths(uint8_t *pucLen, const uint64_t *pullFreq,
                       int lNumSymbols, int lLimit);

/**
 * @brief Assign canonical codes (RFC 1951 §3.2.2) from code lengths.
 *
 * Codes are assigned MSB-first in (length, symbol index) order, then reversed
 * into stream order so the encoder can OR them straight into the bit
 * accumulator and the decoder can index its LUT with a raw peek.
 *
 * @param pucLen       Code length per symbol; 0 marks an unused symbol, which
 *                     receives an all-zero huff_code_t.
 * @param lNumSymbols  Alphabet size.
 * @param pxOut        [out] @p lNumSymbols codes; fully overwritten.
 */
void huff_gen_canonical(const uint8_t *pucLen, int lNumSymbols, huff_code_t *pxOut);

/**
 * @brief Materialise an explicit binary tree from canonical codes.
 *
 * Used by the bitwise decoder — the independent oracle the verification
 * harness cross-checks the table decoders against.
 *
 * @param pxCodes      Codes in stream order (bit 0 is consumed first).
 * @param lNumSymbols  Alphabet size.  n == 1 is degenerate: both root edges
 *                     point at the same leaf, so either bit decodes it.
 * @param pxTree       [out] Node pool to build into; reset here.
 * @return Root node index (also stored in huff_tree_t::lRootIndex).
 */
int huff_rebuild_tree(const huff_code_t *pxCodes, int lNumSymbols, huff_tree_t *pxTree);

/**
 * @brief Longest code length in a length table.
 * @param pucLen       Code lengths, one per symbol.
 * @param lNumSymbols  Number of entries to scan.
 * @return The maximum entry, or 0 when @p lNumSymbols is 0.
 */
int huff_max_code_len(const uint8_t *pucLen, int lNumSymbols);

/**
 * @brief Ceiling of log2: the shortest fixed-width code covering @p lValue
 *        distinct values.
 * @param lValue  Value to cover; must be >= 1.
 * @return Smallest `b` with `2^b >= lValue` (0 for lValue == 1).
 */
int huff_ceil_log2(int lValue);

/**
 * @brief Reverse the low @p lNumBits bits of @p ulValue.
 *
 * Bridges the project's two bit orders: canonical codes are defined MSB-first,
 * the bitstream is LSB-first.
 *
 * @param ulValue   Value whose low bits are reversed; higher bits are ignored.
 * @param lNumBits  Width of the field to reverse, 1..32.
 * @return The reversed field, right-aligned.  Returns 0 when @p lNumBits <= 0.
 */
uint32_t huff_bit_reverse(uint32_t ulValue, int lNumBits);

/* ═══ lut.c ════════════════════════════════════════════════════════════ */

/**
 * @brief Access the shared decode-table instance.
 * @return Pointer to the single, file-scope huff_lut_t (~300 KiB `.bss`).
 * @note One instance per process: not thread-safe, and every
 *       huff_lut_build() overwrites the previous contents.
 */
huff_lut_t *huff_lut_instance(void);

/**
 * @brief Static footprint of this module's scratch storage.
 * @return Total bytes of `.bss` owned by lut.c (the table set plus the
 *         builder's survey arrays); reported by `info`, `dump` and `bench`.
 */
size_t huff_lut_static_bytes(void);

/**
 * @brief Build the decode tables for one stream.
 *
 * Infallible by construction: any prefix that cannot be served by a sub-table
 * (too wide, too sparse, or the arena is exhausted) is marked SLOW and handled
 * by huff_canon_decode(), whose tables are initialised unconditionally.
 *
 * @param pxLut        Table set to populate (use huff_lut_instance()).
 * @param pucLen       Code length per dense symbol index.
 * @param pxCodes      Canonical codes in stream order (huff_gen_canonical()).
 * @param lNumSymbols  Alphabet size.  <= 1 builds the degenerate 1-bit table.
 * @param lHWidth      Requested primary width; clamped to
 *                     [HUFF_MIN_HWIDTH, HUFF_MAX_HWIDTH] and to the longest
 *                     code length.
 * @param bForceCanon  Non-zero: build no LUT at all — every primary slot is
 *                     SLOW (`--method canon`).
 * @return Always HUFF_OK; the int signature keeps call sites uniform.
 */
int huff_lut_build(huff_lut_t *pxLut, const uint8_t *pucLen,
                   const huff_code_t *pxCodes, int lNumSymbols,
                   int lHWidth, int bForceCanon);

/**
 * @brief Build the canonical (Moffat-Turpin) decode tables from code lengths.
 *
 * Fills huff_lut_t::lCount, ::lFirstCode, ::lFirstIndex and ::usSortedSymbols
 * (symbols ordered by length then index — the same order huff_gen_canonical()
 * assigns codes in, which is what makes the lookup valid).
 *
 * @param pxLut        Table set whose canonical tables are populated.
 * @param pucLen       Code length per dense symbol index.
 * @param lNumSymbols  Alphabet size; 0 is tolerated (lMaxLen becomes 1).
 */
void huff_canon_init(huff_lut_t *pxLut, const uint8_t *pucLen, int lNumSymbols);

/**
 * @brief Decode one symbol using the canonical tables (the shared slow path).
 * @param pxLut  Tables previously initialised by huff_canon_init().
 * @param pxBs   Bit reader; exactly the decoded symbol's bits are consumed on
 *               success.
 * @retval >=0  Dense symbol index.
 * @retval -1   Corrupt stream.  One bit is consumed anyway, so the caller's
 *              loop always makes progress and terminates.
 */
int huff_canon_decode(const huff_lut_t *pxLut, huff_bs_t *pxBs);

/* ═══ encode.c ═════════════════════════════════════════════════════════ */

/**
 * @brief Human-readable name of a HUFF_S_* strategy value.
 * @param eStrategy  Strategy constant (HUFF_S_FLAT, HUFF_S_EXT, HUFF_S_CANON).
 * @return "flat", "ext" or "canon"; "?" for any out-of-range value
 *         (bounds-checked on purpose — header bytes are attacker-controlled).
 */
const char *huff_strategy_name(int eStrategy);

/**
 * @brief Compress @p pcInPath into a v3 .huf stream at @p pcOutPath.
 *
 * Two passes: histogram + alphabet choice, then code emission.  Falls back to
 * a STORED block when coding would expand the file (worst case +36 bytes).
 *
 * @param pcInPath   Input file path.  Must be seekable: it is read twice.
 * @param pcOutPath  Output file path; truncated/created.
 * @param pxCfg      Configuration.  Consulted fields: eAlphabet, lLimit,
 *                   szWindowSize, bVerbose.
 * @retval HUFF_OK        Success (including the empty-file and stored cases).
 * @retval HUFF_ERR_IO    Open, read, write or close failure.
 * @retval HUFF_ERR_MEM   I/O window allocation failed.
 * @retval HUFF_ERR_ALPHA `--alphabet utf8` with more than HUFF_MAX_SYMBOLS
 *                        distinct code points.
 * @retval HUFF_ERR_FMT   Internal invariant violated (symbol-table tripwire)
 *                        or length limiting failed.
 */
int huff_encode(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg);

/* ═══ decode.c ═════════════════════════════════════════════════════════ */

/**
 * @brief Parse and validate a stream header plus its symbol table.
 * @param pxFile  Stream positioned at byte 0; on success it is left positioned
 *                at the first payload byte.
 * @param pxHdr   [out] Parsed header.  Use huff_hdr_scratch(): the struct is
 *                ~20 KiB and must not live on the stack.
 * @retval HUFF_OK        Header valid, symbol table loaded.
 * @retval HUFF_ERR_IO    Truncated header or table.
 * @retval HUFF_ERR_FMT   Bad magic, unsupported version, unknown flags, a
 *                        stored block carrying a table, or an impossible code
 *                        length.
 * @retval HUFF_ERR_ALPHA Table larger than this build's HUFF_MAX_SYMBOLS.
 * @note Unknown flags are fatal on purpose: silently mis-decoding a future
 *       format is worse than refusing it.
 */
int huff_read_header(FILE *pxFile, huff_hdr_t *pxHdr);

/**
 * @brief Access the shared header scratch instance.
 * @return Pointer to the single, file-scope huff_hdr_t (~20 KiB `.bss`).
 * @note One instance per process: every huff_read_header() into it overwrites
 *       the previous contents; not thread-safe.
 */
huff_hdr_t *huff_hdr_scratch(void);

/**
 * @brief Decode @p pcInPath to @p pcOutPath using huff_cfg_t::eMethod.
 * @param pcInPath   Encoded .huf input path.
 * @param pcOutPath  Decoded output path; truncated/created.
 * @param pxCfg      Configuration.  eMethod selects the decoder; lHWidth,
 *                   szWindowSize and bVerbose are forwarded to it.
 * @return The selected decoder's return code (see huff_decode_lut(),
 *         huff_decode_bitwise(), huff_decode_canon()).  Unknown methods fall
 *         back to the LUT decoder.
 */
int huff_decode(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg);

/**
 * @brief Decode using the primary LUT + extension sub-tables (+ canonical
 *        fallback for the prefixes the tables decline).  The default decoder.
 * @param pcInPath   Encoded .huf input path.
 * @param pcOutPath  Decoded output path; truncated/created.
 * @param pxCfg      Configuration.  Consulted fields: lHWidth (0 = obey the
 *                   header hint), szWindowSize, bVerbose.
 * @retval HUFF_OK        Decoded.  A size mismatch against the header is
 *                        reported on stderr but is NOT an error: the output
 *                        is written regardless (the external diff harness is
 *                        the arbiter of correctness).
 * @retval HUFF_ERR_IO    Open failure or truncated input.
 * @retval HUFF_ERR_MEM   I/O window allocation failed.
 * @retval HUFF_ERR_FMT   Invalid header or corrupt payload.
 * @retval HUFF_ERR_ALPHA Header's symbol table exceeds this build's cap.
 */
int huff_decode_lut(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg);

/**
 * @brief Decode one bit at a time through an explicit rebuilt tree.
 *
 * Slow by design: it shares no table code with the LUT/canonical paths, so the
 * harness can require all three decoders to agree and catch table bugs a
 * single implementation would hide.
 *
 * @param pcInPath   Encoded .huf input path.
 * @param pcOutPath  Decoded output path; truncated/created.
 * @param pxCfg      Configuration.  Consulted fields: szWindowSize, bVerbose
 *                   (lHWidth is irrelevant to a tree walk).
 * @retval HUFF_OK        Decoded (size mismatches are warned, not failed).
 * @retval HUFF_ERR_IO    Open failure or truncated input.
 * @retval HUFF_ERR_MEM   I/O window allocation failed.
 * @retval HUFF_ERR_FMT   Invalid header, or the walk hit a NIL child
 *                        (corrupt payload).
 * @retval HUFF_ERR_ALPHA Header's symbol table exceeds this build's cap.
 */
int huff_decode_bitwise(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg);

/**
 * @brief Decode using only the canonical (Moffat-Turpin) algorithm — no LUT.
 * @param pcInPath   Encoded .huf input path.
 * @param pcOutPath  Decoded output path; truncated/created.
 * @param pxCfg      Configuration.  Consulted fields: szWindowSize, bVerbose
 *                   (lHWidth is ignored: the LUT is forced off).
 * @retval HUFF_OK        Decoded (size mismatches are warned, not failed).
 * @retval HUFF_ERR_IO    Open failure or truncated input.
 * @retval HUFF_ERR_MEM   I/O window allocation failed.
 * @retval HUFF_ERR_FMT   Invalid header or corrupt payload.
 * @retval HUFF_ERR_ALPHA Header's symbol table exceeds this build's cap.
 */
int huff_decode_canon(const char *pcInPath, const char *pcOutPath, const huff_cfg_t *pxCfg);

#endif /* HUFFMAN_H */