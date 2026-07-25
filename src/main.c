/**
 * @file main.c
 * @brief CLI front end: encode / decode / bench / dump / info.
 *
 * Conventions:
 *   - **stdout** carries machine-readable output only (bench JSON, dump JSON,
 *     info's table).  Diagnostics and `--verbose` stats go to **stderr**, so
 *     `huffman bench x | jq .` always works.
 *   - Process exit codes are distinct per error class (prvExitCode()) so the
 *     harness can tell an expected alphabet overflow from a real regression
 *     without scraping stderr.
 */
#include "huffman.h"

/* ── Monotonic clock (per platform) ───────────────────────────────────── */
#if defined(__unix__) || defined(__APPLE__)
  #include <time.h>
  /**
   * @brief Current time for interval measurement.
   * @return Monotonic seconds (CLOCK_MONOTONIC); immune to wall-clock
   *         adjustments.
   */
  static double prvNowSeconds(void)
  {
      struct timespec xTs;
      clock_gettime(CLOCK_MONOTONIC, &xTs);
      return xTs.tv_sec + xTs.tv_nsec * 1e-9;
  }
#elif defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  /**
   * @brief Current time for interval measurement.
   * @return Seconds derived from the Win32 performance counter (monotonic).
   */
  static double prvNowSeconds(void)
  {
      LARGE_INTEGER xFreq, xCount;
      QueryPerformanceFrequency(&xFreq);
      QueryPerformanceCounter(&xCount);
      return (double)xCount.QuadPart / (double)xFreq.QuadPart;
  }
#else
  #include <time.h>
  /**
   * @brief Current time for interval measurement (portable fallback).
   * @return CPU seconds from clock() — not wall time, but adequate for the
   *         relative comparisons bench makes.
   */
  static double prvNowSeconds(void) { return (double)clock() / CLOCKS_PER_SEC; }
#endif

/**
 * @brief Print usage, including the compile-time limits of *this* build.
 * @param pcProg  argv[0], echoed into the usage lines.
 */
static void prvUsage(const char *pcProg)
{
    fprintf(stderr,
      "Usage:\n"
      "  %s encode <in> <out>  [opts]\n"
      "  %s decode <in> <out>  [opts]\n"
      "  %s bench  <in>        [opts]      (prints JSON on stdout)\n"
      "  %s dump   <in.huf>    [--json F]  (codes + LUT plan, JSON)\n"
      "  %s info   <in.huf>\n"
      "\nOptions:\n"
      "  --alphabet auto|byte|utf8   symbol catalogue       (default auto)\n"
      "  --limit   N                 max code length 12..%d (default %d; 0 = %d)\n"
      "  --hwidth  N                 LUT root width 1..%d   (default: header hint)\n"
      "  --method  lut|bitwise|canon decoder                (default lut)\n"
      "  --window  N                 I/O window bytes       (default %u)\n"
      "  --reps    N                 bench repetitions      (default 1)\n"
      "  --json    FILE              write JSON\n"
      "  --verbose\n"
      "\nExit: 0 ok  1 usage  2 io  3 mem  4 format  5 arg  6 alphabet-overflow\n",
      pcProg, pcProg, pcProg, pcProg, pcProg,
      HUFF_MAX_CODE_LEN, HUFF_DEFAULT_LIMIT, HUFF_MAX_CODE_LEN,
      HUFF_MAX_HWIDTH, HUFF_DEFAULT_WINSZ);
}

/**
 * @brief Map a HUFF_* return code onto a process exit code.
 * @param lRc  Return code from the huff_* API (HUFF_OK..HUFF_ERR_ALPHA).
 * @return 0 ok, 2 io, 3 mem, 4 format, 5 arg, 6 alphabet-overflow; 1 for
 *         anything unrecognised (reserved for usage errors).
 * @note Distinct codes let the harness tell an expected alphabet overflow
 *       (exit 6 => XFAIL) from a real regression without scraping stderr.
 */
static int prvExitCode(int lRc)
{
    switch (lRc) {
        case HUFF_OK:        return 0;
        case HUFF_ERR_IO:    return 2;
        case HUFF_ERR_MEM:   return 3;
        case HUFF_ERR_FMT:   return 4;
        case HUFF_ERR_ARG:   return 5;
        case HUFF_ERR_ALPHA: return 6;
        default:             return 1;   /* 1 = usage */
    }
}

/* ── JSON helpers ─────────────────────────────────────────────────────── */

/**
 * @brief Write one code point as a JSON-string-safe display glyph.
 *
 * Escape pseudo code points render as `<0xNN>`; `"` and `\` are escaped;
 * control characters and DEL become `\uXXXX`; everything else is emitted as
 * literal UTF-8 (the JSON is declared UTF-8, so that is legal and readable).
 *
 * @param pxFile       Destination stream (already inside a JSON string).
 * @param ulCodePoint  Code point, or HUFF_CP_ESCAPE pseudo code point.
 */
static void prvJsonCodePoint(FILE *pxFile, uint32_t ulCodePoint)
{
    if (ulCodePoint >= HUFF_CP_ESCAPE) {
        fprintf(pxFile, "<0x%02X>", (unsigned)(ulCodePoint - HUFF_CP_ESCAPE));
        return;
    }
    if (ulCodePoint == '"')  { fputs("\\\"", pxFile); return; }
    if (ulCodePoint == '\\') { fputs("\\\\", pxFile); return; }
    if (ulCodePoint < 0x20u || ulCodePoint == 0x7Fu) {
        fprintf(pxFile, "\\u%04X", ulCodePoint);
        return;
    }

    uint8_t ucBuf[4];
    int lLen = huff_utf8_encode(ulCodePoint, ucBuf);
    fwrite(ucBuf, 1, (size_t)lLen, pxFile);
}

/**
 * @brief `dump`: emit header, LUT plan and the full code table as JSON.
 *
 * This is the input to viz/visualize.py and to the UI's symbol tables, so the
 * schema is load-bearing — keep the keys stable.
 *
 * @param pcHufPath  Encoded .huf file to inspect.
 * @param pxCfg      Configuration.  Consulted fields: lHWidth (0 = header
 *                   hint), eMethod (HUFF_M_CANON forces a no-LUT plan),
 *                   pcJsonPath (NULL = stdout).
 * @return 0 on success, 1 on any failure (CLI verb convention, not HUFF_*).
 */
static int prvDumpTables(const char *pcHufPath, const huff_cfg_t *pxCfg)
{
    FILE *pxFileIn = fopen(pcHufPath, "rb");
    if (!pxFileIn) { perror(pcHufPath); return 1; }

    huff_hdr_t *pxHdr = huff_hdr_scratch();
    int lRc = huff_read_header(pxFileIn, pxHdr);
    fclose(pxFileIn);
    if (lRc) { fprintf(stderr, "dump: bad header\n"); return 1; }

    static huff_code_t xCodes[HUFF_MAX_SYMBOLS];    /* static: too big for the stack */
    huff_gen_canonical(pxHdr->ucCodeLen, pxHdr->usNumSymbols, xCodes);

    int bStored = (pxHdr->ucFlags & HUFF_F_STORED) != 0;

    /* Rebuild the tables the decoder WOULD build, so the report matches. */
    huff_lut_t *pxLut = huff_lut_instance();
    int lHWidth = pxCfg->lHWidth ? pxCfg->lHWidth : pxHdr->ucHWidthHint;
    if (pxHdr->usNumSymbols)
        huff_lut_build(pxLut, pxHdr->ucCodeLen, xCodes, pxHdr->usNumSymbols,
                       lHWidth, pxCfg->eMethod == HUFF_M_CANON);
    else
        memset(pxLut, 0, sizeof *pxLut);            /* stored/empty: report zeros */

    FILE *pxOut = pxCfg->pcJsonPath ? fopen(pxCfg->pcJsonPath, "w") : stdout;
    if (!pxOut) { perror(pxCfg->pcJsonPath); return 1; }

    fprintf(pxOut, "{\n  \"version\": %u,\n  \"stored\": %s,\n  \"alphabet\": \"%s\",\n",
            pxHdr->ucVersion, bStored ? "true" : "false",
            bStored ? "stored" : ((pxHdr->ucFlags & HUFF_F_UTF8) ? "utf8" : "byte"));
    fprintf(pxOut, "  \"strategy\": \"%s\",\n  \"hwidth\": %d,\n  \"max_len\": %u,\n",
            bStored ? "stored" : huff_strategy_name(pxLut->eStrategy), pxLut->lHWidth,
            pxHdr->ucMaxLen);
    fprintf(pxOut, "  \"original_bytes\": %llu,\n  \"symbol_count\": %llu,\n"
                   "  \"compressed_bits\": %llu,\n  \"num_symbols\": %u,\n",
            (unsigned long long)pxHdr->ullOrigBytes, (unsigned long long)pxHdr->ullSymbolCount,
            (unsigned long long)pxHdr->ullCompressedBits, pxHdr->usNumSymbols);
    fprintf(pxOut, "  \"lut\": {\"primary_entries\": %u, \"ext_tables\": %u, "
                   "\"ext_entries\": %u, \"slow_prefixes\": %u, \"bytes\": %zu, "
                   "\"static_bytes\": %zu, \"p_ext\": %.6f, \"p_slow\": %.6f},\n",
            1u << pxLut->lHWidth, pxLut->ulNumExtTables, pxLut->ulExtEntriesUsed,
            pxLut->ulNumSlowPrefixes, pxLut->szLiveBytes,
            huff_lut_static_bytes() + huff_tree_static_bytes(),
            pxLut->dProbExt, pxLut->dProbSlow);

    fprintf(pxOut, "  \"symbols\": [\n");
    for (int lIdx = 0; lIdx < pxHdr->usNumSymbols; lIdx++) {
        /* Codes are stored LSB-first; humans (and the visualiser) read them
         * MSB-first, so reverse and stringify. */
        char cCodeStr[HUFF_MAX_CODE_LEN + 1];
        uint32_t ulMsbFirst = huff_bit_reverse(xCodes[lIdx].ulBits, xCodes[lIdx].ucLength);
        for (int lBit = xCodes[lIdx].ucLength - 1; lBit >= 0; lBit--)
            cCodeStr[xCodes[lIdx].ucLength - 1 - lBit] = ((ulMsbFirst >> lBit) & 1u) ? '1' : '0';
        cCodeStr[xCodes[lIdx].ucLength] = 0;

        fprintf(pxOut, "    {\"index\": %d, \"codepoint\": %u, \"char\": \"",
                lIdx, pxHdr->ulCodePoint[lIdx]);
        prvJsonCodePoint(pxOut, pxHdr->ulCodePoint[lIdx]);
        fprintf(pxOut, "\", \"utf8\": \"");
        {   /* the symbol's UTF-8 bytes, space-separated hex */
            uint8_t ucBuf[4];
            int lLen = huff_utf8_encode(pxHdr->ulCodePoint[lIdx], ucBuf);
            for (int lByte = 0; lByte < lLen; lByte++)
                fprintf(pxOut, "%s%02x", lByte ? " " : "", ucBuf[lByte]);
        }
        fprintf(pxOut, "\", \"length\": %u, \"code\": \"%s\"}%s\n",
                xCodes[lIdx].ucLength, cCodeStr,
                (lIdx + 1 < pxHdr->usNumSymbols) ? "," : "");
    }
    fprintf(pxOut, "  ]\n}\n");

    if (pxCfg->pcJsonPath) fclose(pxOut);
    return 0;
}

/**
 * @brief `info`: print a human-readable header summary on stdout.
 * @param pcHufPath  Encoded .huf file to inspect.
 * @return 0 on success, 1 if the file or its header could not be read.
 */
static int prvPrintInfo(const char *pcHufPath)
{
    FILE *pxFile = fopen(pcHufPath, "rb");
    if (!pxFile) { perror(pcHufPath); return 1; }

    huff_hdr_t *pxHdr = huff_hdr_scratch();
    int lRc = huff_read_header(pxFile, pxHdr);
    fclose(pxFile);

    const char *pcAlphabet = (pxHdr->ucFlags & HUFF_F_STORED) ? "stored"
                           : ((pxHdr->ucFlags & HUFF_F_UTF8)  ? "utf8" : "byte");
    const char *pcStrategy = (pxHdr->ucFlags & HUFF_F_STORED) ? "stored"
                           : huff_strategy_name(pxHdr->ucStrategy);
    if (lRc) return 1;

    printf("alphabet    : %s\n", pcAlphabet);
    printf("strategy    : %s (hw hint %u)\n", pcStrategy, pxHdr->ucHWidthHint);
    printf("symbols     : %u unique / %llu emitted\n",
           pxHdr->usNumSymbols, (unsigned long long)pxHdr->ullSymbolCount);
    printf("max code len: %u\n", pxHdr->ucMaxLen);
    printf("original    : %llu bytes\n", (unsigned long long)pxHdr->ullOrigBytes);
    printf("payload     : %llu bits\n",  (unsigned long long)pxHdr->ullCompressedBits);
    printf("static mem  : %zu B (lut) + %zu B (tree)\n",
           huff_lut_static_bytes(), huff_tree_static_bytes());
    return 0;
}

/* ── Benchmark: emits JSON on stdout ──────────────────────────────────── */

/**
 * @brief Size of the file at @p pcPath.
 * @param pcPath  Path to probe.
 * @return Size in bytes, or -1 if the file cannot be opened.
 */
static long prvFileSize(const char *pcPath)
{
    FILE *pxFile = fopen(pcPath, "rb");
    if (!pxFile) return -1;
    fseek(pxFile, 0, SEEK_END);
    long lSize = ftell(pxFile);
    fclose(pxFile);
    return lSize;
}

/**
 * @brief `bench`: time encode + all three decoders, print one JSON object.
 *
 * Throughput is reported over **original** bytes so encode and decode numbers
 * are directly comparable.  Artefacts are written next to the input as
 * `<in>.bench.{huf,lut,bw,cn}` and removed on the way out.
 *
 * @param pcInPath  Input file to benchmark.
 * @param pxCfg     Configuration forwarded to every stage (alphabet, limit,
 *                  hwidth, window).
 * @param lReps     Repetitions; each stage's reported time is the mean.
 * @return 0 on success, 1 if any stage failed (temporary files may remain).
 */
static int prvRunBench(const char *pcInPath, huff_cfg_t *pxCfg, int lReps)
{
    char cHufPath[600], cDecLut[600], cDecBitwise[600], cDecCanon[600];
    snprintf(cHufPath,    sizeof cHufPath,    "%s.bench.huf", pcInPath);
    snprintf(cDecLut,     sizeof cDecLut,     "%s.bench.lut", pcInPath);
    snprintf(cDecBitwise, sizeof cDecBitwise, "%s.bench.bw",  pcInPath);
    snprintf(cDecCanon,   sizeof cDecCanon,   "%s.bench.cn",  pcInPath);

    double dEncodeSec = 0, dLutSec = 0, dBitwiseSec = 0, dCanonSec = 0, dStart;
    for (int lRep = 0; lRep < lReps; lRep++) {
        dStart = prvNowSeconds();
        if (huff_encode(pcInPath, cHufPath, pxCfg))            return 1;
        dEncodeSec += prvNowSeconds() - dStart;

        dStart = prvNowSeconds();
        if (huff_decode_lut(cHufPath, cDecLut, pxCfg))         return 1;
        dLutSec += prvNowSeconds() - dStart;

        dStart = prvNowSeconds();
        if (huff_decode_bitwise(cHufPath, cDecBitwise, pxCfg)) return 1;
        dBitwiseSec += prvNowSeconds() - dStart;

        dStart = prvNowSeconds();
        if (huff_decode_canon(cHufPath, cDecCanon, pxCfg))     return 1;
        dCanonSec += prvNowSeconds() - dStart;
    }
    dEncodeSec /= lReps; dLutSec /= lReps; dBitwiseSec /= lReps; dCanonSec /= lReps;

    /* Re-read the header so the report describes what was actually produced. */
    FILE *pxFile = fopen(cHufPath, "rb");
    huff_hdr_t *pxHdr = huff_hdr_scratch();
    huff_read_header(pxFile, pxHdr);
    fclose(pxFile);

    long   lCompBytes = prvFileSize(cHufPath);
    double dOrigMiB   = (double)pxHdr->ullOrigBytes / (1024.0 * 1024.0);
    const char *pcAlphabet = (pxHdr->ucFlags & HUFF_F_STORED) ? "stored"
                           : ((pxHdr->ucFlags & HUFF_F_UTF8)  ? "utf8" : "byte");
    const char *pcStrategy = (pxHdr->ucFlags & HUFF_F_STORED) ? "stored"
                           : huff_strategy_name(pxHdr->ucStrategy);

    printf("{\"orig_bytes\":%llu,\"comp_bytes\":%ld,\"ratio\":%.4f,"
           "\"alphabet\":\"%s\",\"strategy\":\"%s\",\"hwidth\":%u,\"max_len\":%u,"
           "\"nsym\":%u,\"reps\":%d,"
           "\"encode_sec\":%.6f,\"decode_lut_sec\":%.6f,"
           "\"decode_bitwise_sec\":%.6f,\"decode_canon_sec\":%.6f,"
           "\"encode_MBps\":%.2f,\"decode_lut_MBps\":%.2f,"
           "\"decode_bitwise_MBps\":%.2f,\"decode_canon_MBps\":%.2f,"
           "\"static_bytes\":%zu}\n",
           (unsigned long long)pxHdr->ullOrigBytes, lCompBytes,
           pxHdr->ullOrigBytes ? (double)lCompBytes / (double)pxHdr->ullOrigBytes : 0.0,
           pcAlphabet, pcStrategy,
           pxHdr->ucHWidthHint, pxHdr->ucMaxLen, pxHdr->usNumSymbols, lReps,
           dEncodeSec, dLutSec, dBitwiseSec, dCanonSec,
           dEncodeSec  > 0 ? dOrigMiB / dEncodeSec  : 0,
           dLutSec     > 0 ? dOrigMiB / dLutSec     : 0,
           dBitwiseSec > 0 ? dOrigMiB / dBitwiseSec : 0,
           dCanonSec   > 0 ? dOrigMiB / dCanonSec   : 0,
           huff_lut_static_bytes() + huff_tree_static_bytes());

    remove(cHufPath); remove(cDecLut); remove(cDecBitwise); remove(cDecCanon);
    return 0;
}

/* ── CLI ──────────────────────────────────────────────────────────────── */

/**
 * @brief Parse argv, dispatch a verb, and map the result to an exit code.
 *
 * Positional form: `argv[1]` = verb, `argv[2]` = first path, `argv[3]` =
 * second path **iff** it does not start with '-' (so `bench <in> --reps 5`
 * parses).  Option scanning starts after whichever positionals were consumed.
 * Unknown options are ignored on purpose: the UI and the harness append flags
 * liberally, and a hard failure there is more disruptive than a silent
 * default.
 *
 * @param argc  Argument count from the C runtime.
 * @param argv  Argument vector from the C runtime.
 * @return Process exit code: 0 ok, 1 usage, 2 io, 3 mem, 4 format, 5 arg,
 *         6 alphabet-overflow (see prvExitCode()).
 */
int main(int argc, char **argv)
{
    if (argc < 3) { prvUsage(argv[0]); return 1; }

    const char *pcCmd  = argv[1];
    const char *pcArg1 = argv[2];
    const char *pcArg2 = (argc > 3 && argv[3][0] != '-') ? argv[3] : NULL;

    /* Defaults mirror the usage text; keep the two in sync. */
    huff_cfg_t xCfg;
    xCfg.lHWidth      = 0;                      /* 0 = obey the header hint */
    xCfg.lLimit       = HUFF_DEFAULT_LIMIT;
    xCfg.eAlphabet    = HUFF_ALPHA_AUTO;
    xCfg.eMethod      = HUFF_M_LUT;
    xCfg.szWindowSize = HUFF_DEFAULT_WINSZ;
    xCfg.bVerbose     = 0;
    xCfg.pcJsonPath   = NULL;
    int lReps = 1;

    for (int lArg = pcArg2 ? 4 : 3; lArg < argc; lArg++) {
        if (!strcmp(argv[lArg], "--hwidth") && lArg + 1 < argc) {
            xCfg.lHWidth = atoi(argv[++lArg]);
            /* Clamp rather than reject: 0 stays "use the hint". */
            if (xCfg.lHWidth && xCfg.lHWidth < HUFF_MIN_HWIDTH) xCfg.lHWidth = HUFF_MIN_HWIDTH;
            if (xCfg.lHWidth > HUFF_MAX_HWIDTH)                 xCfg.lHWidth = HUFF_MAX_HWIDTH;
        } else if (!strcmp(argv[lArg], "--limit") && lArg + 1 < argc) {
            xCfg.lLimit = atoi(argv[++lArg]);
            if (xCfg.lLimit <= 0 || xCfg.lLimit > HUFF_MAX_CODE_LEN) xCfg.lLimit = HUFF_MAX_CODE_LEN;
        } else if (!strcmp(argv[lArg], "--window") && lArg + 1 < argc) {
            xCfg.szWindowSize = (size_t)atol(argv[++lArg]);
            if (xCfg.szWindowSize < 1024) xCfg.szWindowSize = 1024;   /* refill churn floor */
        } else if (!strcmp(argv[lArg], "--reps") && lArg + 1 < argc) {
            lReps = atoi(argv[++lArg]);
            if (lReps < 1) lReps = 1;
        } else if (!strcmp(argv[lArg], "--alphabet") && lArg + 1 < argc) {
            const char *pcAlpha = argv[++lArg];
            xCfg.eAlphabet = !strcmp(pcAlpha, "byte") ? HUFF_ALPHA_BYTE :
                             !strcmp(pcAlpha, "utf8") ? HUFF_ALPHA_UTF8 : HUFF_ALPHA_AUTO;
        } else if (!strcmp(argv[lArg], "--method") && lArg + 1 < argc) {
            const char *pcMethod = argv[++lArg];
            xCfg.eMethod = !strcmp(pcMethod, "bitwise") ? HUFF_M_BITWISE :
                           !strcmp(pcMethod, "canon")   ? HUFF_M_CANON   : HUFF_M_LUT;
        } else if (!strcmp(argv[lArg], "--json") && lArg + 1 < argc) {
            xCfg.pcJsonPath = argv[++lArg];
        } else if (!strcmp(argv[lArg], "--verbose")) {
            xCfg.bVerbose = 1;
        }
    }

    if (!strcmp(pcCmd, "encode")) {
        if (!pcArg2) { prvUsage(argv[0]); return 1; }
        int lRc = huff_encode(pcArg1, pcArg2, &xCfg);
        /* --json after encode means "describe what you just wrote"; clear
         * lHWidth so the dump reflects the header hint, not a CLI override. */
        if (!lRc && xCfg.pcJsonPath) {
            huff_cfg_t xDumpCfg = xCfg;
            xDumpCfg.lHWidth = 0;
            prvDumpTables(pcArg2, &xDumpCfg);
        }
        return prvExitCode(lRc);
    }
    if (!strcmp(pcCmd, "decode")) {
        if (!pcArg2) { prvUsage(argv[0]); return 1; }
        return prvExitCode(huff_decode(pcArg1, pcArg2, &xCfg));
    }
    if (!strcmp(pcCmd, "bench")) return prvRunBench(pcArg1, &xCfg, lReps);
    if (!strcmp(pcCmd, "dump"))  return prvDumpTables(pcArg1, &xCfg);
    if (!strcmp(pcCmd, "info"))  return prvPrintInfo(pcArg1);

    prvUsage(argv[0]);
    return 1;
}