# Project A4 — Concurrent Data Structures and Memory Coherence
#
#   make            build/{htbench,htstress,fsbench}            (-O2 -march=native)
#   make test       scripts/validate.sh: functional + randomized stress tests, every strategy,
#                   stripe count, padding and allocator (prints pass counts; non-zero on failure)
#   make tsan       scripts/tsan.sh: ThreadSanitizer build of htstress for every strategy (must be
#                   clean), then the two deliberately buggy builds (see ht.h) to show what TSan
#                   does and does not catch
#   make asan       AddressSanitizer + UBSan build of the stress tests (malloc allocator, so a
#                   use-after-free would be visible)
#   make clean
#
# Build and test on the development cores only:  taskset -c 0,10 make test

CC      ?= cc
BUILD   ?= build
COMMON_DIR := ../../00_common/code
CFLAGS  := -std=gnu11 -O2 -march=native -g -Wall -Wextra -pthread -I$(COMMON_DIR)/include -Isrc
LDLIBS  := -lm -pthread
COMMON  := $(wildcard $(COMMON_DIR)/src/*.c)
HDRS    := $(wildcard src/*.h) $(wildcard $(COMMON_DIR)/include/*.h)
LIBSRC  := src/ht.c src/benchutil.c $(COMMON)

PROGRAMS := htbench htstress fsbench
SAN_TSAN := -fsanitize=thread -O1 -g
SAN_ASAN := -fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g

.PHONY: all clean test tsan asan print-cflags

all: $(PROGRAMS:%=$(BUILD)/%)

$(BUILD)/%: src/%.c $(LIBSRC) $(HDRS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $< $(LIBSRC) -o $@ $(LDLIBS)

# sanitizer and bug-variant builds of htstress (used by scripts/tsan.sh and `make asan`)
$(BUILD)/htstress-tsan: src/htstress.c $(LIBSRC) $(HDRS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(SAN_TSAN) $< $(LIBSRC) -o $@ $(LDLIBS)
$(BUILD)/htstress-tsan-bug-size: src/htstress.c $(LIBSRC) $(HDRS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(SAN_TSAN) -DBUG_UNLOCKED_SIZE $< $(LIBSRC) -o $@ $(LDLIBS)
$(BUILD)/htstress-tsan-bug-cta: src/htstress.c $(LIBSRC) $(HDRS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(SAN_TSAN) -DBUG_CHECK_THEN_ACT $< $(LIBSRC) -o $@ $(LDLIBS)
$(BUILD)/htstress-bug-size: src/htstress.c $(LIBSRC) $(HDRS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -DBUG_UNLOCKED_SIZE $< $(LIBSRC) -o $@ $(LDLIBS)
$(BUILD)/htstress-bug-cta: src/htstress.c $(LIBSRC) $(HDRS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -DBUG_CHECK_THEN_ACT $< $(LIBSRC) -o $@ $(LDLIBS)
$(BUILD)/htstress-asan: src/htstress.c $(LIBSRC) $(HDRS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(SAN_ASAN) $< $(LIBSRC) -o $@ $(LDLIBS)

print-cflags:
	@echo '$(CFLAGS)'

test: all
	scripts/validate.sh

tsan: $(BUILD)/htstress-tsan $(BUILD)/htstress-tsan-bug-size $(BUILD)/htstress-tsan-bug-cta \
      $(BUILD)/htstress-bug-size $(BUILD)/htstress-bug-cta
	scripts/tsan.sh

asan: $(BUILD)/htstress-asan
	scripts/asan.sh

clean:
	rm -rf $(BUILD)
