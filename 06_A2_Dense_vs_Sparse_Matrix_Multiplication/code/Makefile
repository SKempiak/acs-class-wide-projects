# Project A2 — Dense vs. Sparse Matrix Multiplication
#
#   make               build/mmbench (timing driver), build/mmprobe (roofs), build/mmtest (tests)
#   make test          check-scalar + the correctness suite, then the suite again under
#                      ASan+UBSan and under ThreadSanitizer (scripts/validate.sh)
#   make check-scalar  disassemble the scalar translation unit; fail on any packed-FP instruction
#   make print-cflags  flags recorded in every raw run's build.txt
#   make clean
#
# Two kernel translation units:
#   src/scalar_kernels.c  -O3 -march=native -fno-tree-vectorize -fno-tree-slp-vectorize
#                         (same ISA and FMA contraction, but no auto-vectorization)
#   src/simd_kernels.c    -O3 -march=native, explicit AVX2/FMA intrinsics
# Everything else (driver, CSR utilities, generators, reference) uses the base flags.

CC      ?= gcc
BUILD   ?= build
SAN     ?=
CFLAGS  := -std=gnu11 -O3 -march=native -g -Wall -Wextra -fopenmp -I../../00_common/code/include -Isrc $(SAN)
SCALAR_CFLAGS := $(CFLAGS) -fno-tree-vectorize -fno-tree-slp-vectorize
LDLIBS  := -lm -fopenmp $(SAN)

COMMON  := ../../00_common/code/src/common.c
HEADERS := src/mm.h src/pmu.h ../../00_common/code/include/common.h
LIBOBJ  := $(BUILD)/csr.o $(BUILD)/scalar_kernels.o $(BUILD)/simd_kernels.o $(BUILD)/pmu.o $(BUILD)/common.o

.PHONY: all clean test check-scalar print-cflags
all: $(BUILD)/mmbench $(BUILD)/mmprobe $(BUILD)/mmtest

$(BUILD)/scalar_kernels.o: src/scalar_kernels.c $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(SCALAR_CFLAGS) -c $< -o $@

$(BUILD)/common.o: $(COMMON) $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.c $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/mmbench: $(BUILD)/bench.o $(LIBOBJ)
	$(CC) $^ -o $@ $(LDLIBS)
$(BUILD)/mmtest: $(BUILD)/test.o $(LIBOBJ)
	$(CC) $^ -o $@ $(LDLIBS)
$(BUILD)/tsan_control: src/tsan_control.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)
$(BUILD)/mmprobe: $(BUILD)/probe.o $(BUILD)/pmu.o $(BUILD)/common.o
	$(CC) $^ -o $@ $(LDLIBS)

# The scalar unit must contain no packed single-precision arithmetic (…ps); it must contain
# scalar FMA (…ss), i.e. it differs from the SIMD unit only in vector width.
check-scalar: $(BUILD)/scalar_kernels.o
	@if objdump -d --no-show-raw-insn $< | grep -E '\bv?(add|sub|mul|div|fmadd[0-9]+|fnmadd[0-9]+|fmsub[0-9]+)ps\b'; then \
	  echo "check-scalar: FAIL (packed FP instructions above)"; exit 1; fi
	@n=$$(objdump -d --no-show-raw-insn $< | grep -cE '\bvfmadd[0-9]+ss\b'); \
	  echo "check-scalar: ok (no packed FP arithmetic; $$n scalar vfmadd*ss instructions)"

test: all check-scalar
	./scripts/validate.sh

print-cflags:
	@echo 'kernels: $(CFLAGS) | scalar unit: $(SCALAR_CFLAGS)'

clean:
	rm -rf build
