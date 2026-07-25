# ═══════════════════════════════════════════════════════════════════════════
#  Huffman Lab — build matrix, corpus, verification, profiling reports.
#
#  Targets of interest:
#     all (default) release binary ./huffman
#     tools         all three binaries (release + gprof + valgrind)
#     corpus/fetch  populate in/ (synthetic / real-world)
#     verify        external round-trip matrix (ui/tools.py)
#     reports       gprof + cachegrind + callgrind + massif into reports/
#     ui            build + serve the Flask front end on :5000
#     clean/clean-out/distclean
#
#  Knobs:  CC= SYMS= INPUT= REPS= TIER= ONLY= MAX_BYTES=
#  See README.md §5 for the full table.  in/ is user data: never cleaned.
# ═══════════════════════════════════════════════════════════════════════════

# ── Toolchain ────────────────────────────────────────────────────────────
CC      ?= gcc
CSTD     = -std=c99 -D_POSIX_C_SOURCE=200809L   # POSIX macro: clock_gettime
CWARN    = -Wall -Wextra -Wpedantic
LDLIBS   = -lm                                  # log2() in the entropy model

# Dense alphabet cap -> -DHUFF_MAX_SYMBOLS.  Must be a power of two (the
# code-point hash masks low bits) and <= 32767 (uint16 tree node indices).
#   4096  : plenty for Latin/Cyrillic/logs/JSON      (~600 KiB .bss)
#   16384 : needed for CJK wiki dumps / subtitles    (~1.3 MiB .bss)
SYMS    ?= 4096

SRC := src/bitstream.c src/utf8.c src/tree.c src/lut.c \
       src/encode.c src/decode.c src/main.c
HDR := src/huffman.h

ARCH := $(shell uname -m 2>/dev/null)
DEFS := -DHUFF_MAX_SYMBOLS=$(SYMS)

# Three flavours, three object trees: they must never share objects.
REL_FLAGS := $(CSTD) $(CWARN) $(DEFS) -O3 -DNDEBUG
ifeq ($(ARCH),x86_64)
  REL_FLAGS += -march=native -mtune=native
endif
PG_FLAGS  := $(CSTD) $(CWARN) $(DEFS) -O2 -g -pg -fno-omit-frame-pointer
DBG_FLAGS := $(CSTD) $(CWARN) $(DEFS) -O2 -g -fno-omit-frame-pointer

BIN_REL := huffman
BIN_PG  := huffman-pg
BIN_DBG := huffman-dbg

REL_DIR := build/rel
PG_DIR  := build/pg
DBG_DIR := build/dbg

REL_OBJ := $(SRC:src/%.c=$(REL_DIR)/%.o)
PG_OBJ  := $(SRC:src/%.c=$(PG_DIR)/%.o)
DBG_OBJ := $(SRC:src/%.c=$(DBG_DIR)/%.o)

# ── Corpus / reports knobs ───────────────────────────────────────────────
INPUT     ?= in/high-redundancy/lorem-repeated.txt   # profiled workload
REPS      ?= 5                                       # bench repetitions
TIER      ?=                                         # verify: full|medium|smoke
MAX_BYTES ?= 8388608                                 # fetch: slice per file

.PHONY: all tools profile dbg dirs corpus fetch verify reports ui \
        report-gprof report-cachegrind report-callgrind report-massif \
        clean clean-out distclean docs

all: $(BIN_REL)
tools: $(BIN_REL) $(BIN_PG) $(BIN_DBG)
profile: $(BIN_PG)
dbg: $(BIN_DBG)

$(REL_DIR) $(PG_DIR) $(DBG_DIR):
	mkdir -p $@

# Every object depends on the central header: it carries the budgets.
$(REL_DIR)/%.o: src/%.c $(HDR) | $(REL_DIR)
	$(CC) $(REL_FLAGS) -c -o $@ $<
$(PG_DIR)/%.o:  src/%.c $(HDR) | $(PG_DIR)
	$(CC) $(PG_FLAGS)  -c -o $@ $<
$(DBG_DIR)/%.o: src/%.c $(HDR) | $(DBG_DIR)
	$(CC) $(DBG_FLAGS) -c -o $@ $<

$(BIN_REL): $(REL_OBJ)
	$(CC) $(REL_FLAGS) -o $@ $^ $(LDLIBS)
$(BIN_PG): $(PG_OBJ)
	$(CC) $(PG_FLAGS)  -o $@ $^ $(LDLIBS)
$(BIN_DBG): $(DBG_OBJ)
	$(CC) $(DBG_FLAGS) -o $@ $^ $(LDLIBS)

# ── in/ and out/ ─────────────────────────────────────────────────────────
# ui/paths.py owns the directory contract; the Makefile only invokes it.
dirs:
	python3 -c "import sys; sys.path.insert(0,'ui'); import paths; paths.ensure_tree()"

corpus: dirs                      ## generate the deterministic synthetic cases
	python3 ui/corpus.py --write $(if $(ONLY),--only $(ONLY),)

fetch: dirs                       ## download real-world samples (optional, network)
	python3 ui/corpus.py --fetch --max-bytes $(MAX_BYTES) $(if $(ONLY),--only $(ONLY),)

# ── external round-trip verification (never inside the coder) ────────────
verify: $(BIN_REL) dirs
	python3 ui/tools.py --verify $(if $(TIER),--tier $(TIER),) $(if $(ONLY),--only $(ONLY),)

# ── automated reports -> reports/ (never out/) ───────────────────────────
# gprof: run from reports/ so gmon.out lands there instead of the repo root.
report-gprof: $(BIN_PG) dirs
	cd reports && ../$(BIN_PG) bench ../$(INPUT) --reps $(REPS) > bench-pg.json
	gprof -b ./$(BIN_PG) reports/gmon.out > reports/gprof.txt
	@echo "  -> reports/gprof.txt"

report-cachegrind: $(BIN_DBG) dirs
	valgrind --tool=cachegrind --cache-sim=yes --branch-sim=yes \
	         --cachegrind-out-file=reports/cachegrind.out \
	         ./$(BIN_DBG) bench $(INPUT) --reps 1 \
	         > reports/bench-cg.json 2> reports/cachegrind.log
	-cg_annotate reports/cachegrind.out > reports/cachegrind.txt
	@echo "  -> reports/cachegrind.out  reports/cachegrind.txt"

report-callgrind: $(BIN_DBG) dirs
	valgrind --tool=callgrind --callgrind-out-file=reports/callgrind.out \
	         ./$(BIN_DBG) bench $(INPUT) --reps 1 > /dev/null 2>&1
	-callgrind_annotate reports/callgrind.out > reports/callgrind.txt

report-massif: $(BIN_DBG) dirs
	valgrind --tool=massif --massif-out-file=reports/massif.out \
	         ./$(BIN_DBG) bench $(INPUT) --reps 1 > /dev/null 2>&1
	-ms_print reports/massif.out > reports/massif.txt

reports: report-gprof report-cachegrind report-callgrind report-massif

# ── documentation (mirrors the CI build; needs doxygen + graphviz) ───────
docs:
	doxygen Doxyfile
	@echo "  -> docs/html/index.html"

ui: $(BIN_REL) dirs
	python3 ui/app.py

# ── cleaning: in/ is user data and is NEVER touched ──────────────────────
clean:
	rm -rf build $(BIN_REL) $(BIN_PG) $(BIN_DBG) gmon.out

clean-out:
	python3 -c "import sys; sys.path.insert(0,'ui'); import paths; \
	            print(paths.clean_out(), 'entries removed from out/')"

distclean: clean clean-out
	rm -rf reports docs
	@echo "in/ left intact — delete it by hand if you really mean it"