# A3 Approximate Membership Filters — build
#
#   make            build/amqbench (benchmark driver), build/amqtest (unit tests),
#                   build/amqtest_san (the same tests with ASan + UBSan)
#   make test       amqtest, amqtest_san --quick and scripts/validate.sh (exit != 0 on failure)
#   make clean
#
# All timed data come from build/amqbench via scripts/run.sh (see README.md).
CC      ?= cc
BUILD   ?= build
COMMON_DIR := ../../00_common/code
CFLAGS  := -std=gnu11 -O2 -g -Wall -Wextra -I$(COMMON_DIR)/include
SANFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer \
            -fno-sanitize-recover=undefined -I$(COMMON_DIR)/include
LDLIBS  := -lm -lpthread

COMMON  := $(wildcard $(COMMON_DIR)/src/*.c)
HEADERS := src/amq.h $(wildcard $(COMMON_DIR)/include/*.h)

.PHONY: all clean test print-cflags
all: $(BUILD)/amqbench $(BUILD)/amqtest $(BUILD)/amqtest_san

$(BUILD)/amqbench: src/amqbench.c src/amq.c $(COMMON) $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) src/amqbench.c src/amq.c $(COMMON) -o $@ $(LDLIBS)

$(BUILD)/amqtest: src/amqtest.c src/amq.c $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) src/amqtest.c src/amq.c -o $@ $(LDLIBS)

$(BUILD)/amqtest_san: src/amqtest.c src/amq.c $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(SANFLAGS) src/amqtest.c src/amq.c -o $@ $(LDLIBS)

test: all
	./scripts/validate.sh

print-cflags:
	@echo $(CFLAGS)

clean:
	rm -rf $(BUILD)
