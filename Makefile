# QNX-DeterministicGuard v2.0 — Host POSIX & QNX SDP 8.0 (`qcc`) Makefile
# Zero warnings policy: -std=c11 -Wall -Wextra -Werror -O2 -pedantic

# Force clang by default while allowing `make CC=gcc` override
ifeq ($(origin CC), default)
CC := clang
endif
QCC      ?= qcc
CFLAGS   ?= -std=c11 -Wall -Wextra -Werror -O2 -pedantic
CPPFLAGS := -Iinclude
LDFLAGS  ?= -pthread

BUILD_DIR := build
CORE_SRCS := src/qdg_clock.c src/qdg_crc32c.c src/qdg_ring.c src/qdg_ipc.c src/qdg_watchdog.c src/qdg_aps_sandbox.c

HOST_BENCH_BIN := $(BUILD_DIR)/qdg_bench
HOST_TEST_BIN  := $(BUILD_DIR)/test_qdg_unit

QNX_X86_64_BIN  := $(BUILD_DIR)/qdg_bench_nto_x86_64
QNX_AARCH64_BIN := $(BUILD_DIR)/qdg_bench_nto_aarch64le

.PHONY: all test bench qnx-x86_64 qnx-aarch64 clean

all: $(HOST_BENCH_BIN) $(HOST_TEST_BIN)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(HOST_BENCH_BIN): $(CORE_SRCS) src/qdg_main.c include/qnx_detguard.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_main.c $(LDFLAGS) -o $@

$(HOST_TEST_BIN): $(CORE_SRCS) tests/test_qdg_unit.c include/qnx_detguard.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CORE_SRCS) tests/test_qdg_unit.c $(LDFLAGS) -o $@

test: $(HOST_TEST_BIN) $(HOST_BENCH_BIN)
	./$(HOST_TEST_BIN)
	./$(HOST_BENCH_BIN) --json

# Native QNX SDP 8.0 Cross-Compilation Targets (requires `source ~/qnx800/qnxsdp-env.sh`)
qnx-x86_64: $(CORE_SRCS) src/qdg_main.c include/qnx_detguard.h | $(BUILD_DIR)
	$(QCC) -Vgcc_ntox86_64 -Wall -Wextra -Werror -O2 $(CPPFLAGS) $(CORE_SRCS) src/qdg_main.c -o $(QNX_X86_64_BIN)

qnx-aarch64: $(CORE_SRCS) src/qdg_main.c include/qnx_detguard.h | $(BUILD_DIR)
	$(QCC) -Vgcc_ntoaarch64le -Wall -Wextra -Werror -O2 $(CPPFLAGS) $(CORE_SRCS) src/qdg_main.c -o $(QNX_AARCH64_BIN)

clean:
	rm -rf $(BUILD_DIR)
