# Project A1 — Advanced OS and CPU feature exploration (SMT co-scheduling, THP/TLB)
#
#   make            build/a1bench, build/faultbench, build/a1test, build/stolenprobe
#   make test       scripts/validate.sh: a1test (correctness/sanity) + ASan/UBSan and TSan builds
#                   of a1test; run under `taskset -c 0,10` on the shared machine
#   make clean
#
# -O2 -march=native: the kernels use AVX2/FMA intrinsics; -O2 keeps the chase/FMA chains as
# written (no -ffast-math, so FMA chains are never re-associated).

CC      ?= cc
BUILD   ?= build
CFLAGS  := -std=gnu11 -O2 -march=native -g -Wall -Wextra -pthread -I../../00_common/code/include -Isrc
LDLIBS  := -lm -pthread

PROGRAMS := a1bench faultbench a1test stolenprobe
COMMON   := $(wildcard ../../00_common/code/src/*.c)
HEADERS  := $(wildcard ../../00_common/code/include/*.h) $(wildcard src/*.h)

.PHONY: all clean test sanitize print-cflags

all: $(PROGRAMS:%=$(BUILD)/%)

$(BUILD)/%: src/%.c $(COMMON) $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $< $(COMMON) -o $@ $(LDLIBS)

# Sanitizer builds of the self-test (ASan+UBSan; TSan for the threaded measurement path).
$(BUILD)/a1test_asan: src/a1test.c $(COMMON) $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -O1 -fno-omit-frame-pointer -DA1_SANITIZED -fsanitize=address,undefined -fno-sanitize-recover=all $< $(COMMON) -o $@ $(LDLIBS)
$(BUILD)/a1test_tsan: src/a1test.c $(COMMON) $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -O1 -DA1_SANITIZED -fsanitize=thread $< $(COMMON) -o $@ $(LDLIBS)

sanitize: $(BUILD)/a1test_asan $(BUILD)/a1test_tsan

print-cflags:
	@echo '$(CFLAGS)'

test: all sanitize
	scripts/validate.sh

clean:
	rm -rf $(BUILD)
