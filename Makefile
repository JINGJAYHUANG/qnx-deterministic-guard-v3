# QNX-DeterministicGuard v3.0 — Host POSIX & QNX SDP 8.0 (`qcc`) Makefile
# Zero warnings policy: -std=c11 -Wall -Wextra -Werror -O2 -pedantic
# Zero dynamic heap allocation across all targets (verified via `nm -u`).

ifeq ($(origin CC), default)
CC := clang
endif
QCC       ?= qcc
CFLAGS    ?= -std=c11 -Wall -Wextra -Werror -O2 -pedantic
QNXCFLAGS ?= -std=c11 -D_QNX_SOURCE=1 -Wall -Wextra -Werror -O2 -pedantic
CPPFLAGS  := -Iinclude
LDFLAGS   ?= -pthread

BUILD_DIR := build
CORE_SRCS := src/qdg_clock.c src/qdg_crc32c.c src/qdg_ring.c src/qdg_ipc.c src/qdg_watchdog.c src/qdg_sched_sandbox.c src/qdg_resmgr.c

HOST_BENCH_BIN  := $(BUILD_DIR)/qdg_bench
HOST_TEST_BIN   := $(BUILD_DIR)/test_qdg_unit
HOST_SERVER_BIN := $(BUILD_DIR)/qdg_server
HOST_CLIENT_BIN := $(BUILD_DIR)/qdg_client

QNX_X86_BENCH_BIN  := $(BUILD_DIR)/qdg_bench_nto_x86_64
QNX_X86_TEST_BIN   := $(BUILD_DIR)/test_qdg_unit_nto_x86_64
QNX_X86_SERVER_BIN := $(BUILD_DIR)/qdg_server_nto_x86_64
QNX_X86_CLIENT_BIN := $(BUILD_DIR)/qdg_client_nto_x86_64

QNX_ARM_BENCH_BIN  := $(BUILD_DIR)/qdg_bench_nto_aarch64le
QNX_ARM_TEST_BIN   := $(BUILD_DIR)/test_qdg_unit_nto_aarch64le
QNX_ARM_SERVER_BIN := $(BUILD_DIR)/qdg_server_nto_aarch64le
QNX_ARM_CLIENT_BIN := $(BUILD_DIR)/qdg_client_nto_aarch64le

.PHONY: all test bench qnx-x86_64 qnx-aarch64 rebuild

all: $(HOST_BENCH_BIN) $(HOST_TEST_BIN) $(HOST_SERVER_BIN) $(HOST_CLIENT_BIN)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(HOST_BENCH_BIN): $(CORE_SRCS) src/qdg_main.c include/qnx_detguard.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_main.c $(LDFLAGS) -o $@

$(HOST_TEST_BIN): $(CORE_SRCS) tests/test_qdg_unit.c include/qnx_detguard.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CORE_SRCS) tests/test_qdg_unit.c $(LDFLAGS) -o $@

$(HOST_SERVER_BIN): $(CORE_SRCS) src/qdg_server.c include/qnx_detguard.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_server.c $(LDFLAGS) -o $@

$(HOST_CLIENT_BIN): $(CORE_SRCS) src/qdg_client.c include/qnx_detguard.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_client.c $(LDFLAGS) -o $@

test: all
	./$(HOST_TEST_BIN)
	./$(HOST_BENCH_BIN) --json

bench: $(HOST_BENCH_BIN)
	./$(HOST_BENCH_BIN) --json

rebuild:
	$(MAKE) -B all

# Native QNX SDP 8.0 Cross-Compilation Targets (requires `source ~/qnx800/qnxsdp-env.sh`)
qnx-x86_64: $(CORE_SRCS) src/qdg_main.c src/qdg_server.c src/qdg_client.c tests/test_qdg_unit.c include/qnx_detguard.h | $(BUILD_DIR)
	$(QCC) -Vgcc_ntox86_64 $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_main.c -o $(QNX_X86_BENCH_BIN)
	$(QCC) -Vgcc_ntox86_64 $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) tests/test_qdg_unit.c -o $(QNX_X86_TEST_BIN)
	$(QCC) -Vgcc_ntox86_64 $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_server.c -o $(QNX_X86_SERVER_BIN)
	$(QCC) -Vgcc_ntox86_64 $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_client.c -o $(QNX_X86_CLIENT_BIN)

qnx-aarch64: $(CORE_SRCS) src/qdg_main.c src/qdg_server.c src/qdg_client.c tests/test_qdg_unit.c include/qnx_detguard.h | $(BUILD_DIR)
	$(QCC) -Vgcc_ntoaarch64le $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_main.c -o $(QNX_ARM_BENCH_BIN)
	$(QCC) -Vgcc_ntoaarch64le $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) tests/test_qdg_unit.c -o $(QNX_ARM_TEST_BIN)
	$(QCC) -Vgcc_ntoaarch64le $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_server.c -o $(QNX_ARM_SERVER_BIN)
	$(QCC) -Vgcc_ntoaarch64le $(QNXCFLAGS) $(CPPFLAGS) $(CORE_SRCS) src/qdg_client.c -o $(QNX_ARM_CLIENT_BIN)
