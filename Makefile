# ── Toolchain ────────────────────────────────────────────────────────────
CC      ?= gcc
CSTD     = -std=c99 -D_POSIX_C_SOURCE=200809L
CWARN    = -Wall -Wextra -Wpedantic
LDLIBS   = -lm
SRC := src/bitstream.c src/utf8.c src/tree.c src/lut.c \
       src/encode.c src/decode.c src/main.c
HDR := src/huffman.h
ARCH := $(shell uname -m 2>/dev/null)
# Release: fast.
REL_FLAGS := $(CSTD) $(CWARN) -O3 -DNDEBUG
ifeq ($(ARCH),x86_64)
  REL_FLAGS += -march=native -mtune=native
endif
# gprof: -pg needs frame pointers and a normal exit() to flush gmon.out.
PG_FLAGS  := $(CSTD) $(CWARN) -O2 -g -pg -fno-omit-frame-pointer
# valgrind/cachegrind: *no* -march=native (valgrind rejects AVX-512 etc.)
DBG_FLAGS := $(CSTD) $(CWARN) -O2 -g -fno-omit-frame-pointer
BIN_REL := huffman
BIN_PG  := huffman-pg
BIN_DBG := huffman-dbg
REL_DIR := build/rel
PG_DIR  := build/pg
DBG_DIR := build/dbg
REPORTS := reports
CORPUS  := corpus
REL_OBJ := $(SRC:src/%.c=$(REL_DIR)/%.o)
PG_OBJ  := $(SRC:src/%.c=$(PG_DIR)/%.o)
DBG_OBJ := $(SRC:src/%.c=$(DBG_DIR)/%.o)
INPUT ?= $(CORPUS)/utf8_cjk.txt
REPS  ?= 5
.PHONY: all tools profile dbg clean reports report-gprof report-cachegrind \
        report-callgrind report-massif verify corpus ui
all: $(BIN_REL)
tools: $(BIN_REL) $(BIN_PG) $(BIN_DBG)
profile: $(BIN_PG)
dbg: $(BIN_DBG)
$(REL_DIR) $(PG_DIR) $(DBG_DIR) $(REPORTS) $(CORPUS):
	mkdir -p $@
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
# ── Automated reports (the UI calls the same tools directly) ─────────────
corpus: | $(CORPUS)
	python3 ui/tools.py --write-corpus $(CORPUS)
report-gprof: $(BIN_PG) corpus | $(REPORTS)
	cd $(REPORTS) && ../$(BIN_PG) bench ../$(INPUT) --reps $(REPS) > bench-pg.json
	gprof -b ./$(BIN_PG) $(REPORTS)/gmon.out > $(REPORTS)/gprof.txt
	@echo "  -> $(REPORTS)/gprof.txt"
report-cachegrind: $(BIN_DBG) corpus | $(REPORTS)
	valgrind --tool=cachegrind --cache-sim=yes --branch-sim=yes \
	         --cachegrind-out-file=$(REPORTS)/cachegrind.out \
	         ./$(BIN_DBG) bench $(INPUT) --reps 1 \
	         > $(REPORTS)/bench-cg.json 2> $(REPORTS)/cachegrind.log
	-cg_annotate $(REPORTS)/cachegrind.out > $(REPORTS)/cachegrind.txt
	@echo "  -> $(REPORTS)/cachegrind.out  $(REPORTS)/cachegrind.txt"
report-callgrind: $(BIN_DBG) corpus | $(REPORTS)
	valgrind --tool=callgrind --callgrind-out-file=$(REPORTS)/callgrind.out \
	         ./$(BIN_DBG) bench $(INPUT) --reps 1 > /dev/null 2>&1
	-callgrind_annotate $(REPORTS)/callgrind.out > $(REPORTS)/callgrind.txt
report-massif: $(BIN_DBG) corpus | $(REPORTS)
	valgrind --tool=massif --massif-out-file=$(REPORTS)/massif.out \
	         ./$(BIN_DBG) bench $(INPUT) --reps 1 > /dev/null 2>&1
	-ms_print $(REPORTS)/massif.out > $(REPORTS)/massif.txt
reports: report-gprof report-cachegrind report-callgrind report-massif
# ── Stage-0: external round-trip verification (never inside the coder) ───
verify: $(BIN_REL) corpus
	python3 ui/tools.py --verify
ui: $(BIN_REL)
	python3 ui/app.py
clean:
	rm -rf build $(BIN_REL) $(BIN_PG) $(BIN_DBG) $(REPORTS) gmon.out