# QNX-DeterministicGuard (`qnx_detguard` v2.0)

[![License: MIT](https://img.shields.io/badge/License-MIT-10b981.svg)](LICENSE)
[![Standard: ISO C11](https://img.shields.io/badge/C11-Zero%20Heap%20Allocation-0284c7.svg)](include/qnx_detguard.h)
[![Target: QNX SDP 8.0](https://img.shields.io/badge/Target-QNX%20Neutrino%20SDP%208.0%20%7C%20POSIX-7c3aed.svg)](Makefile)

**QNX-DeterministicGuard (`qnx_detguard` v2.0)** is a **zero-allocation, deterministic ISO C11 real-time microkernel IPC, Castagnoli CRC-32C frame verifier, cache-line isolated lock-free telemetry ring, and fault-tolerant safety watchdog engine** built for **QNX Software Development Platform (SDP) 8.0 (`QNX Everywhere`)** with a portable POSIX rendezvous fallback for macOS and Linux CI/host verification.

---

## Core Architectural Guarantees

1. **Provably Zero Dynamic Heap Allocations (`0` `malloc`/`calloc`/`realloc`/`free`)**:
   - Every runtime structure (`qdg_frame_t`, `qdg_ring_t`, `qdg_ipc_channel_t`, `qdg_watchdog_t`) is statically sized and caller-allocated (`nm -u build/qdg_bench` contains zero heap allocator symbols). Eliminates allocator non-determinism, fragmentation, and heap page faults under `mlockall(MCL_CURRENT | MCL_FUTURE)`.
2. **Exact 64-Byte Cache-Line Wire Frame + RFC 3720 CRC-32C Verification (`src/qdg_crc32c.c`)**:
   - `_Static_assert(sizeof(qdg_frame_t) == 64)` guarantees zero implicit compiler tail padding across `x86_64` and `aarch64le`.
   - Precomputed `.rodata` Castagnoli CRC-32C (`0x1EDC6F41` / reflected `0x82F63B78`) authenticates bytes `[0..59]` on every IPC send/receive and ring buffer write, verified against all four IETF RFC 3720 Appendix B.4 test vectors.
3. **QNX Neutrino 8.0 Priority-Inheriting IPC + Portable POSIX Fallback (`src/qdg_ipc.c`)**:
   - **Native QNX 8.0 (`#ifdef __QNXNTO__`)**: Uses `ChannelCreate(_NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT | _NTO_CHF_PRIVATE)` — deliberately **omitting `_NTO_CHF_FIXED_PRIORITY`** so the QNX microkernel boosts server thread priority to match high-priority clients (`MsgSend`), pairs synchronous rendezvous with `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, ...)`, handles `_PULSE_CODE_UNBLOCK` (`MsgError(..., ETIMEDOUT)`) so timed-out clients never hang in `STATE_REPLY`, and uses upward non-blocking `MsgSendPulse` to prevent mutual `MsgSend` deadlocks.
   - **Host POSIX Fallback (`#else`)**: Emulates QNX `STATE_SEND` / `STATE_REPLY`, priority-ordered pulses, CRC-32C `EBADMSG` rejection, and `CLOCK_MONOTONIC` client-timeout unblocking on macOS and Linux with `0` heap allocations.
4. **Cache-Line Isolated Lock-Free SPSC Black-Box Ring (`src/qdg_ring.c`)**:
   - Separates `head` and `tail` `atomic_size_t` cursors onto distinct 64-byte `_Alignas(64)` cache lines to eliminate SMP false sharing across multi-core x86_64 and ARM Cortex-A72/A76 (`Raspberry Pi 4B / 5`) cores.
5. **Deterministic 4-State Fault-Tolerant Watchdog (`src/qdg_watchdog.c`)**:
   - Enforces monotonic sequence numbers, monotonic deadline windows (`clock_gettime(CLOCK_MONOTONIC)`), and CRC fault budgets across `INIT -> NOMINAL -> DEGRADED -> SAFE_HALT` (latching safe state) while recording tamper-evident diagnostic frames into the lock-free black-box ring.

---

## Quickstart: Host POSIX Verification (`macOS` / `Linux`)

```bash
# 1. Compile with strict C11 -Wall -Wextra -Werror -O2 -pedantic & run C11 unit + concurrency tests
make clean test

# 2. Run the automated Python + C symbol-table & cross-target verification suite
PYTHONDONTWRITEBYTECODE=1 python3 -B -m pytest -v
```

---

## Cross-Compiling & Running on QNX SDP 8.0 (`QEMU x86_64` or `Raspberry Pi 4B / 5`)

1. Obtain a free non-commercial **QNX Everywhere (QNX SDP 8.0)** license via myQNX and source the environment:
   ```bash
   source ~/qnx800/qnxsdp-env.sh
   ```
2. Cross-compile with `qcc` (`0` warnings):
   ```bash
   # For QNX SDP 8.0 Quick Start QEMU x86_64 Target Image:
   make qnx-x86_64

   # For Raspberry Pi 4B / Raspberry Pi 5 (aarch64le BSP / Quick Start Image):
   make qnx-aarch64
   ```
3. Copy and execute on your QNX 8.0 target over SSH:
   ```bash
   scp -o User=qnxuser build/qdg_bench_nto_x86_64 <qnx-target-ip>:/tmp/qdg_bench
   ssh -l qnxuser <qnx-target-ip> "/tmp/qdg_bench --json"
   ```
   On native QNX Neutrino 8.0, `execution_backend` reports `"qnx-neutrino-8.0-native"` and `is_native_qnx_neutrino_target` reports `true`.

---

## Cloud Verification Notebook (`QNX8_QEMU_Cloud_Verification_Colab.ipynb`)

To run heavy multi-threaded Linux `x86_64` POSIX stress benchmarks and `qemu-system-x86_64` target harness checks without consuming local laptop disk space, open `QNX8_QEMU_Cloud_Verification_Colab.ipynb` in Google Colab (automatically releases the VM via `runtime.unassign()` inside `finally:`).

## License

Released under the [MIT License](LICENSE).
