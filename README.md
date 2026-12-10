# QNX-DeterministicGuard (`qnx_detguard` v3.0)

[![License: MIT](https://img.shields.io/badge/License-MIT-10b981.svg)](LICENSE)
[![Standard: ISO C11](https://img.shields.io/badge/C11-Zero%20Heap%20Allocation-0284c7.svg)](include/qnx_detguard.h)
[![Target: QNX OS 8.0](https://img.shields.io/badge/Target-QNX%20OS%208.0%20%7C%20POSIX-7c3aed.svg)](Makefile)
[![Demo Video: YouTube 1080p](https://img.shields.io/badge/Demo%20Video-YouTube%201080p-ef4444.svg)](https://www.youtube.com/watch?v=oetZlMI-kuQ)

> **1080p Narrated Demo Video**: [Watch QNX-DeterministicGuard v3.0 on YouTube](https://www.youtube.com/watch?v=oetZlMI-kuQ) · **Codelab & Grader (`100/100`)**: [`codelab/`](codelab/)

**QNX-DeterministicGuard (`qnx_detguard` v3.0)** is a **zero-heap-allocation ISO C11 real-time microkernel safety supervisor, `/dev/detguard` Resource Manager, `SCHED_SPORADIC` + `CLOCK_THREAD_CPUTIME_ID` execution-budget watchdog, `procmgr_ability()` least-privilege sandbox, and hands-on QNX 7.x → QNX OS 8.0 migration codelab** built for **QNX Software Development Platform (SDP) 8.0 (`QNX Everywhere`)** with a cycle-accurate POSIX & 2-process loopback twin for `macOS` and `Linux` CI.

---

## Authentic QNX OS 8.0 Architecture (Zero Legacy QNX 7.x APIs)

1. **Provably Zero Dynamic Heap Allocations (`0` `malloc`/`calloc`/`realloc`/`free`)**:
   - Every runtime object (`qdg_frame_t`, `qdg_ring_t`, `qdg_ipc_channel_t`, `qdg_watchdog_t`, `qdg_sched_sandbox_t`, `qdg_resmgr_state_t`) is statically sized and caller-allocated.
   - `nm -u` confirms **0 dynamic heap symbols** across **all four** built binaries (`qdg_bench`, `test_qdg_unit`, `qdg_server`, `qdg_client`).
2. **QNX OS 8.0 Native 64-Bit `rcvid_t` Priority-Inheriting IPC (`src/qdg_ipc.c`)**:
   - Uses 64-bit `rcvid_t` everywhere (avoiding QNX 7.x 32-bit `int` truncation), attaches locally via `ConnectAttach(0U, ...)` without retired `<sys/netmgr.h>` / `ND_LOCAL_NODE`, omits `_NTO_CHF_FIXED_PRIORITY` so dynamic priority inheritance remains active, handles `_PULSE_CODE_UNBLOCK` with `MsgError(unblock_rcvid, -1)` (preserving exact kernel unblock reason and all 64 bits via `sival_ptr`), and verifies RFC 3720 CRC-32C **server-side** (`MsgError(rcvid, EBADMSG)`).
3. **QNX OS 8.0 `SCHED_SPORADIC` Budgeting & `CLOCK_THREAD_CPUTIME_ID` Overrun Watchdog (`src/qdg_sched_sandbox.c`)**:
   - Replaces discontinued QNX 7.x Adaptive Partitioning (APS) with authentic QNX OS 8.0 **`SCHED_SPORADIC`** (`sched_ss_low_priority`, `sched_ss_repl_period`, `sched_ss_init_budget`, `sched_ss_max_repl`) enforcing a `>= 10%` CPU reserve for `procnto`/System and deterministic priority demotion on budget overrun, paired with `TimerCreate(CLOCK_THREAD_CPUTIME_ID)` + `SIGEV_PULSE_INIT(..., QDG_PULSE_CPU_OVERRUN, ...)` execution-time overrun detection.
4. **Fixed `procmgr_ability()` Least-Privilege Lockdown (`src/qdg_sched_sandbox.c`)**:
   - Bitwise-ORs `PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK` into **every individual `PROCMGR_AID_*` argument** (`FORK`, `SPAWN`, `MEM_ADD`, `MEM_PHYS`, `IO`, `PATHSPACE`), terminated cleanly with `PROCMGR_AID_EOL`, and actively verifies `fork()` denial (`EPERM`) after locking.
   - Telemetry explicitly separates kernel enforcement from host simulation via `"sandbox_enforcement_mode"`: `"qnx-kernel-procmgr-ability"` (native QNX OS 8.0 kernel `fork()` denial) vs. `"posix-host-capability-twin"` (portable POSIX host capability twin).
5. **Authentic `/dev/detguard` Resource Manager & True 2-Process Isolation (`src/qdg_resmgr.c`, `src/qdg_server.c`, `src/qdg_client.c`)**:
   - On QNX OS 8.0 (`__QNXNTO__`): mounts **`/dev/detguard`** via `dispatch_create` + `iofunc_attr_init` + `resmgr_attach` (supporting live `cat /dev/detguard` JSON telemetry and binary/command writes) and exposes named IPC service `qnx_detguard_v3` via `name_attach`/`name_open` across isolated processes.
   - On `macOS`/`Linux` hosts: executes a zero-heap 2-process `127.0.0.1` loopback twin (`qdg_server` ↔ `qdg_client --fault-demo`) with zero temporary socket files.
6. **Zero Busy-Spin RTOS Hygiene & 64-Byte Cache-Line Guarantees (`src/qdg_crc32c.c`, `src/qdg_ring.c`, `src/qdg_watchdog.c`, `src/qdg_main.c`)**:
   - `_Static_assert(sizeof(qdg_frame_t) == 64U)`, RFC 3720 CRC-32C (`0x1EDC6F41` / `0xE3069283`), `_Alignas(64)` lock-free SPSC ring, latching `INIT -> NOMINAL -> DEGRADED -> SAFE_HALT` watchdog, and condition-variable/`nanosleep` synchronization (zero `SCHED_FIFO`-starving spin loops).

---

## Quickstart: Host POSIX Verification (`macOS` / `Linux`)

```bash
# 1. Build all 4 zero-heap C11 binaries (-std=c11 -Wall -Wextra -Werror -O2 -pedantic)
make -B all

# 2. Run 9/9 C11 unit, concurrency & 2-process suites + v3.0 JSON benchmark
make test

# 3. Run live 2-process /dev/detguard fault-injection demo
./build/qdg_server --port 19808 --max-reqs 10 &
./build/qdg_client --port 19808 --fault-demo

# 4. Run QNX OS 8.0 header-accurate ABI verifier + 8-stage behavioral Codelab grader
python3 scripts/qnx8_abi_check.py
python3 scripts/run_codelab_grader.py

# 5. Run full automated pytest verification suite
PYTHONDONTWRITEBYTECODE=1 python3 -B -m pytest -v
```

---

## Cross-Compiling & Running on QNX SDP 8.0 (`QEMU x86_64` or `Raspberry Pi 4B / 5`)

1. Obtain a free non-commercial **QNX Everywhere (QNX SDP 8.0)** license via myQNX and source the environment:
   ```bash
   source ~/qnx800/qnxsdp-env.sh
   ```
2. Cross-compile all four v3.0 binaries with `qcc` (`0` warnings):
   ```bash
   # QNX SDP 8.0 Quick Start QEMU x86_64 Target Image:
   make qnx-x86_64

   # Raspberry Pi 4B / Raspberry Pi 5 (aarch64le):
   make qnx-aarch64
   ```
3. Copy and execute natively on your QNX OS 8.0 target:
   ```bash
   scp -o User=qnxuser build/*_nto_x86_64 <qnx-target-ip>:/tmp/
   ssh -l qnxuser <qnx-target-ip> "/tmp/test_qdg_unit_nto_x86_64 && /tmp/qdg_bench_nto_x86_64 --json"
   ```
   On native QNX OS 8.0, `execution_backend` reports `"qnx-neutrino-8.0-native"` and `is_native_qnx_neutrino_target` reports `true`. Launching `/tmp/qdg_server_nto_x86_64` mounts `/dev/detguard` so `cat /dev/detguard` streams live JSON telemetry while `/tmp/qdg_client_nto_x86_64 --fault-demo` runs cross-process fault injection via `name_open()`.

---

## Hands-On QNX 7.x → QNX OS 8.0 Migration Codelab (`CODELAB.md`)

See [`CODELAB.md`](CODELAB.md) for the complete 45-minute interactive 5-lab migration tutorial with side-by-side QNX 7.x vs. QNX OS 8.0 diffs and automated behavioral grading (`scripts/run_codelab_grader.py`).

## Cloud Verification Notebook (`QNX8_QEMU_Cloud_Verification_Colab.ipynb`)

Open [`QNX8_QEMU_Cloud_Verification_Colab.ipynb`](QNX8_QEMU_Cloud_Verification_Colab.ipynb) in Google Colab to execute a clean `git clone`, Linux `x86_64` C11 build, 0-heap `nm -u` audit, 2-process fault-injection demo, QNX OS 8.0 ABI verification, and `qemu-system-x86_64` harness check (with automatic `runtime.unassign()` inside `finally:`).

## License

Released under the [MIT License](LICENSE).
