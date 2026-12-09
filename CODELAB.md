# QNX 7.x → QNX OS 8.0 Determinism, Resource Manager & Security Migration Lab

**Project**: `QNX-DeterministicGuard` (`qnx_detguard` v3.0)  
**Target Tracks**: QNX Global Hackathon 2026 — *Best Codelab or Tutorial (`$3,500`)* & *Best Use of QNX-Specific Technologies (`$3,500`)*  
**Estimated Completion Time**: 45 Minutes (5 Progressive Migration & Architecture Labs + Automated Behavioral & ABI Grader)  
**Hardware Required**: **None!** Runs natively on **QNX SDP 8.0 inside QEMU (`mkqnximage --run`)**, Raspberry Pi 4B/5 (`aarch64le`), or any `macOS` / `Linux` laptop via our zero-heap POSIX + 2-process loopback twin.

---

## Why This Migration Lab Exists

Teams porting safety-critical automotive ADAS, medical robotics, and industrial control code from **QNX Neutrino 7.x** (or Linux) onto **BlackBerry QNX OS 8.0 (`QNX Everywhere`)** repeatedly hit **five silent compile, ABI, scheduling, and security landmines**:

| Lab | QNX 7.x / Naive Code Landmine | Authentic QNX OS 8.0 Replacement (This Repo) | Behavioral Verification |
|---|---|---|---|
| **Lab 1** | 32-bit `int rcvid` truncation, retired `<sys/netmgr.h>` (`ND_LOCAL_NODE`), `_NTO_CHF_FIXED_PRIORITY` priority inversion, hardcoded `MsgError(sival_int, ETIMEDOUT)`, client-side CRC skip | 64-bit **`rcvid_t`**, `ConnectAttach(0U, ...)`, dynamic priority inheritance, **`MsgError(unblock_rcvid, -1)`** via `sival_ptr`, server-side **`EBADMSG`** CRC-32C rejection (`src/qdg_ipc.c`) | `./build/test_qdg_unit --lab 1` + `scripts/qnx8_abi_check.py` |
| **Lab 2** | **Discontinued QNX 7.x APS (`<sys/sched_aps.h>` / `SchedCtl(SCHED_APS_CREATE_PARTITION)`)** — hard-fails compilation on QNX SDP 8.0! | **`SCHED_SPORADIC`** (`sched_ss_low_priority`, `sched_ss_repl_period`, `sched_ss_init_budget`, `sched_ss_max_repl`) + **`>= 10%`** System reserve + **`CLOCK_THREAD_CPUTIME_ID`** (`src/qdg_sched_sandbox.c`) | `./build/test_qdg_unit --lab 2` |
| **Lab 3** | Broken `procmgr_ability(0, ADN_NONROOT\|AOP_DENY\|AOP_LOCK, AID_FORK, ...)` — flags alone have ability ID `0 == PROCMGR_AID_EOL` and drop **ZERO** privileges (and skip `root`!) | Bitwise-OR **`PROCMGR_ADN_ROOT \| PROCMGR_ADN_NONROOT \| PROCMGR_AOP_DENY \| PROCMGR_AOP_LOCK`** into **every** `PROCMGR_AID_*` (`FORK`, `SPAWN`, `MEM_ADD`, `MEM_PHYS`, `IO`, `PATHSPACE`) + `TimerCreate(CLOCK_THREAD_CPUTIME_ID)` overrun pulse (`src/qdg_sched_sandbox.c`) | `./build/test_qdg_unit --lab 3` + `scripts/qnx8_abi_check.py` |
| **Lab 4** | Heap jitter (`malloc`/`free`), false cache-line sharing, and tight `while` busy-spins that starve lower-priority threads under `SCHED_FIFO` | 0-heap 64-byte `_Static_assert` RFC 3720 CRC-32C frames, `_Alignas(64)` lock-free SPSC ring, condition-variable / `nanosleep` waits, latching `SAFE_HALT` watchdog (`src/qdg_crc32c.c`, `src/qdg_ring.c`, `src/qdg_watchdog.c`, `src/qdg_main.c`) | `./build/test_qdg_unit --lab 4` + `nm -u` 0-heap check |
| **Lab 5** | Single-process threads sharing memory instead of microkernel fault isolation | Authentic QNX OS 8.0 **`/dev/detguard` Resource Manager** (`resmgr_attach`, `dispatch_create`, `iofunc_attr_init`, `iofunc_read_verify`/`write_verify`, `SETIOV`, `_RESMGR_NPARTS`) + true **2-process** `name_attach`/`name_open` client/server fault injection (`src/qdg_resmgr.c`, `src/qdg_server.c`, `src/qdg_client.c`) | `./build/test_qdg_unit --lab 5` + live `qdg_server`/`qdg_client` |

Run the **Behavioral Codelab & QNX OS 8.0 ABI Grader** at any time:
```bash
python3 scripts/run_codelab_grader.py
```

---

## Lab 0: Environment Setup — QNX SDP 8.0 QEMU Target or Host POSIX Twin (5 min)

### Option A: Native QNX SDP 8.0 on QEMU (`x86_64` or `aarch64le`)
1. Claim a free non-commercial **QNX Everywhere (SDP 8.0)** license via myQNX and install **QNX SDP 8.0** using QNX Software Center.
2. Source the QNX toolchain and boot an ephemeral QEMU target:
   ```bash
   source ~/qnx800/qnxsdp-env.sh
   mkdir -p ~/qnx_qemu_ws && cd ~/qnx_qemu_ws
   mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub
   mkqnximage --run
   ```
3. Cross-compile all four zero-heap v3.0 binaries (`qdg_bench`, `test_qdg_unit`, `qdg_server`, `qdg_client`) with `-std=c11 -Wall -Wextra -Werror -O2 -pedantic`:
   ```bash
   make qnx-x86_64
   # Or for Raspberry Pi 4B / 5:
   # make qnx-aarch64
   ```
4. Deploy and run natively inside QNX 8.0 QEMU:
   ```bash
   scp -o User=root build/*_nto_x86_64 <qemu-ip>:/tmp/
   ssh -l root <qemu-ip> "/tmp/test_qdg_unit_nto_x86_64 && /tmp/qdg_bench_nto_x86_64 --json"
   ```

### Option B: Instant Host POSIX + 2-Process Loopback Twin (`macOS` / `Linux`)
No SDP installed yet? Build all four binaries and run the full behavioral + QNX OS 8.0 ABI verification suite in under 2 seconds:
```bash
make -B all
make test
python3 scripts/run_codelab_grader.py
```

---

## Lab 1: 64-Bit `rcvid_t`, Priority Inheritance & `STATE_REPLY` Unblock (8 min)

### Why QNX 7.x IPC Code Breaks Silently on QNX OS 8.0
1. **64-Bit `rcvid_t` Promotion**: In QNX 7.x, receive IDs fit in 32-bit `int`. In **QNX OS 8.0**, `rcvid_t` is a **64-bit signed integer**. Assigning `int rcvid = MsgReceive(...)` or reading `buf.pulse.value.sival_int` silently truncates the upper 32 bits, breaking `MsgReply()` and `_PULSE_CODE_UNBLOCK` cleanup!
2. **Qnet Removal**: `<sys/netmgr.h>` and `ND_LOCAL_NODE` were retired in QNX OS 8.0; local attachment uses node `0U`.
3. **Priority Inheritance Trap**: Passing `_NTO_CHF_FIXED_PRIORITY` to `ChannelCreate()` disables QNX microkernel priority inheritance, exposing a priority-63 Autonomous Emergency Braking (`AEB`) client to preemption by a priority-25 logger.
4. **Unblock Reason Preservation**: On `_PULSE_CODE_UNBLOCK`, calling `MsgError(unblock_rcvid, -1)` (NOT hardcoded `ETIMEDOUT`) tells `procnto` to complete the unblock with the client's exact kernel reason (`ETIMEDOUT`, `EINTR`, etc.).
5. **Server-Side Wire Authentication**: Rejecting corrupted CRC-32C frames on the **server** via `MsgError(rcvid, EBADMSG)` protects the safety supervisor even against compromised client processes.

### Before (Broken QNX 7.x Pattern) vs. After (QNX OS 8.0 — `src/qdg_ipc.c`)
```diff
- #include <sys/netmgr.h>
- ch->coid_self = ConnectAttach(ND_LOCAL_NODE, 0, ch->chid, _NTO_SIDE_CHANNEL, 0);
+ /* Local node is 0U in QNX OS 8.0 (Qnet / <sys/netmgr.h> removed). */
+ ch->coid_self = ConnectAttach(0U, 0, ch->chid, _NTO_SIDE_CHANNEL, 0);

- int rcvid = MsgReceive(ch->chid, &buf, sizeof(buf), &info);
- if (rcvid == 0 && buf.pulse.code == _PULSE_CODE_UNBLOCK) {
-     (void)MsgError(buf.pulse.value.sival_int, ETIMEDOUT); /* TRUNCATES 64-bit rcvid_t! */
- }
+ rcvid_t rcvid = MsgReceive(ch->chid, &buf, sizeof(buf), &info);
+ if (rcvid == (rcvid_t)0 && buf.pulse.code == _PULSE_CODE_UNBLOCK) {
+     rcvid_t unblock_rcvid = (rcvid_t)(intptr_t)buf.pulse.value.sival_ptr;
+     (void)MsgError(unblock_rcvid, -1); /* Full 64-bit rcvid_t + preserve unblock reason */
+ }
```

### Hands-On Verification
```bash
./build/test_qdg_unit --lab 1
python3 scripts/qnx8_abi_check.py
```
**Expected Proof**: Priority pulses deliver `63 -> 25 -> 10`, a single-bit CRC corruption increments `msg_crc_rejected` server-side and returns `QDG_ERR_CRC_MISMATCH` (`EBADMSG`), an 8 ms client timeout unblocks cleanly from a 40 ms server stall, and the compiled QNX OS 8.0 ABI harness proves `rcvid_t = 0x0000000500001234LL` and `0x0000000900005678LL` survive untruncated.

---

## Lab 2: Migrating Off Discontinued QNX 7.x APS to QNX OS 8.0 `SCHED_SPORADIC` (9 min)

### Why `<sys/sched_aps.h>` Fails on QNX OS 8.0
BlackBerry **discontinued and removed Adaptive Partitioning (APS)** (`<sys/sched_aps.h>` and `SchedCtl(SCHED_APS_CREATE_PARTITION, ...)`) in **QNX OS 8.0**. Any legacy code or tutorial referencing `sched_aps.h` fails to compile under QNX SDP 8.0 `qcc`.

### The Authentic QNX OS 8.0 Replacement (`src/qdg_sched_sandbox.c`)
Replace APS with POSIX/QNX OS 8.0 **`SCHED_SPORADIC`** bounded execution budgets + **`>= 10%` System CPU reserve** + per-thread **`CLOCK_THREAD_CPUTIME_ID`** overrun detection:
- Each thread runs at foreground `sched_priority` (`63` for `Safety_AEB`) while within `sched_ss_init_budget` (`55 ms` per `100 ms` `sched_ss_repl_period`).
- Exhausting the budget deterministically demotes the thread to background `sched_ss_low_priority` (`20`), preventing a runaway loop from starving `procnto` or sibling real-time tasks.
- At the next replenishment period (`sched_ss_repl_period`), the kernel restores full budget and normal priority.

### Before (Removed QNX 7.x APS) vs. After (QNX OS 8.0 `SCHED_SPORADIC`)
```diff
- #include <sys/sched_aps.h>
- sched_aps_create_parms parms;
- parms.name = "Safety_AEB";
- parms.budget_percent = 55;
- SchedCtl(SCHED_APS_CREATE_PARTITION, &parms, sizeof(parms)); /* FAILS ON QNX 8.0! */
+ pthread_attr_setinheritsched(attr, PTHREAD_EXPLICIT_SCHED);
+ pthread_attr_setschedpolicy(attr, SCHED_SPORADIC);
+ struct sched_param param;
+ memset(&param, 0, sizeof(param));
+ param.sched_priority               = t->normal_priority;  /* 63 */
+ param.sched_ss_low_priority        = t->low_priority;     /* 20 */
+ param.sched_ss_repl_period.tv_nsec = 100000000L;          /* 100 ms */
+ param.sched_ss_init_budget.tv_nsec =  55000000L;          /*  55 ms */
+ param.sched_ss_max_repl            = 1;
+ pthread_attr_setschedparam(attr, &param);
```

### Hands-On Verification
```bash
./build/test_qdg_unit --lab 2
```
**Expected Proof**: `Safety_AEB` (55%) + `Cockpit_HMI` (30%) leaves 15% for System; registering a greedy 10% task is rejected (`QDG_ERR_CAPACITY`, enforcing the `>= 10%` floor); consuming `40 ms + 20 ms = 60 ms > 55 ms` demotes `Safety_AEB` from priority `63 -> 20`; advancing past the `100 ms` replenishment window restores priority `63`.

---

## Lab 3: `CLOCK_THREAD_CPUTIME_ID` Overrun Pulse & Fixing `procmgr_ability()` (9 min)

### Two Critical QNX OS 8.0 Security & Watchdog Details
1. **The Silent `procmgr_ability()` Varargs Bug**:
   In QNX OS 8.0, `procmgr_ability(pid, entry_1, entry_2, ..., PROCMGR_AID_EOL)` expects **domain (`PROCMGR_ADN_*`) + operation (`PROCMGR_AOP_*`) + ability ID (`PROCMGR_AID_*`) bitwise-OR'd into EVERY single argument**. Passing `PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK` as a separate standalone argument has low ability-ID bits equal to `0` (`PROCMGR_AID_EOL`) — terminating parsing immediately and leaving the process **completely unlocked**! Additionally, omitting `PROCMGR_ADN_ROOT` leaves root processes (such as default QNX QEMU test shells) unrestricted.
2. **Thread CPU Execution Overrun Timer (`CLOCK_THREAD_CPUTIME_ID`)**:
   Pairing `TimerCreate(CLOCK_THREAD_CPUTIME_ID, &ev)` + `SIGEV_PULSE_INIT(..., QDG_PULSE_CPU_OVERRUN, task_id)` + `TimerSettime(...)` counts **only actual CPU execution time** of the thread and injects a high-priority `QDG_PULSE_CPU_OVERRUN` pulse if a task exceeds its hard slice limit.

### Before (Drops ZERO Privileges!) vs. After (Locked Root & Non-Root — `src/qdg_sched_sandbox.c`)
```diff
- procmgr_ability(
-     0,
-     PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK, /* BUG: low bits == AID_EOL! */
-     PROCMGR_AID_FORK,
-     PROCMGR_AID_SPAWN,
-     PROCMGR_AID_EOL
- );
+ const unsigned deny_lock =
+     PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK;
+ procmgr_ability(
+     0,
+     deny_lock | PROCMGR_AID_FORK,
+     deny_lock | PROCMGR_AID_SPAWN,
+     deny_lock | PROCMGR_AID_MEM_ADD,
+     deny_lock | PROCMGR_AID_MEM_PHYS,
+     deny_lock | PROCMGR_AID_IO,
+     deny_lock | PROCMGR_AID_PATHSPACE,
+     PROCMGR_AID_EOL
+ );
```

### Hands-On Verification
```bash
./build/test_qdg_unit --lab 3
python3 scripts/qnx8_abi_check.py
```
**Expected Proof**: Overrunning the `8 ms` `CLOCK_THREAD_CPUTIME_ID` watchdog emits `QDG_PULSE_CPU_OVERRUN`, `qdg_sandbox_lock_least_privilege()` locks all 6 abilities for both root and non-root domains, and `qdg_sandbox_guarded_fork()` confirms `fork()` fails with `EPERM`.

---

## Lab 4: Zero-Heap 64B Wire Frames, Lock-Free Ring & Zero `SCHED_FIFO` Busy-Spins (7 min)

### Real-Time Determinism Checklist
1. **Zero Heap Symbols (`0` `malloc`/`calloc`/`realloc`/`free`)**: All buffers are statically sized (`_Static_assert(sizeof(qdg_frame_t) == 64U)`).
2. **RFC 3720 Castagnoli CRC-32C (`0x1EDC6F41`)**: Exhaustively tested against all 4 RFC 3720 vectors (`"123456789" -> 0xE3069283`) and every single-bit flip across all 64 wire bytes.
3. **Eliminate `SCHED_FIFO` Busy-Spin Starvation (`src/qdg_main.c`)**:
   ```diff
   - while (!atomic_load_explicit(&g_bench.server_ready, memory_order_acquire)) { /* spins! */ }
   + pthread_mutex_lock(&g_bench.ready_mtx);
   + while (!g_bench.server_ready) {
   +     pthread_cond_wait(&g_bench.ready_cv, &g_bench.ready_mtx);
   + }
   + pthread_mutex_unlock(&g_bench.ready_mtx);
   ```
   And on SPSC ring full/empty backpressure, threads invoke `qdg_sleep_ns(1000ULL)` (`nanosleep`) instead of tight spin loops.

### Hands-On Verification
```bash
./build/test_qdg_unit --lab 4
for b in build/qdg_bench build/test_qdg_unit build/qdg_server build/qdg_client; do
  nm -u "$b" | grep -E "(^|[[:space:]])_?(malloc|calloc|realloc|free)$" || echo "$b: 0 HEAP SYMBOLS"
done
```

---

## Lab 5: QNX OS 8.0 `/dev/detguard` Resource Manager & 2-Process Fault Isolation (7 min)

### True Microkernel Separation (`src/qdg_resmgr.c`, `src/qdg_server.c`, `src/qdg_client.c`)
Instead of running client and server inside one shared address space, **QNX-DeterministicGuard v3.0** separates them into two independent OS processes:
- **Process 1 (`qdg_server`)**:
  - On **QNX OS 8.0 (`__QNXNTO__`)**: Creates a `dispatch_t` via `dispatch_create()`, initializes POSIX attributes via `iofunc_attr_init(&attr, S_IFNAM | 0666U, NULL, NULL)`, mounts **`/dev/detguard`** via `resmgr_attach()`, attaches named IPC service **`qnx_detguard_v3`** via `name_attach()` + `message_attach()`, locks its own abilities via `procmgr_ability()` (denying `FORK`, `SPAWN`, `MEM_ADD`, `MEM_PHYS`, `IO`, `PATHSPACE`), and enters `dispatch_block()` / `dispatch_handler()`. Any process or shell can inspect live JSON telemetry with `cat /dev/detguard`!
  - On **POSIX Hosts (`macOS`/`Linux`)**: Runs an identical zero-heap isolated server process over `127.0.0.1` loopback stream IPC (zero temporary socket files on disk).
- **Process 2 (`qdg_client`)**:
  - Connects across process boundaries (`name_open("qnx_detguard_v3", 0U)` on QNX OS 8.0; loopback port on POSIX host) and executes a live 5-step fault-injection sequence:
    1. Valid CRC-32C actuator command → `NOMINAL`
    2. Single-bit corrupted CRC-32C frame → server rejects with **`EBADMSG`** (`crc_rejected = 1`)
    3. Sporadic CPU budget overrun (`60 ms > 50 ms`) → `Safety_AEB` demoted `63 → 20` + `QDG_PULSE_CPU_OVERRUN`
    4. Sandbox capability probe → server confirms `fork()` denied with **`EPERM`**
    5. Watchdog deadline miss (`200 ms >= 3 × 50 ms`) → latching **`SAFE_HALT`** + live `/dev/detguard` JSON telemetry snapshot!

### Hands-On Live 2-Process Demo
```bash
# Terminal 1 (or background): launch isolated /dev/detguard supervisor server
./build/qdg_server --port 19808 --max-reqs 10 &

# Terminal 2: launch isolated client & run live 5-step fault injection
./build/qdg_client --port 19808 --fault-demo

# Run Lab 5 automated multi-process unit test:
./build/test_qdg_unit --lab 5
```

---

## Final Checkpoint: Run the Automated Behavioral & QNX OS 8.0 ABI Grader

```bash
python3 scripts/run_codelab_grader.py
```

### Bonus Negative-Regression Challenge (Verify the Grader Cannot Be Fooled!)
Unlike regex-only graders, `scripts/run_codelab_grader.py` **compiles and executes** real QNX OS 8.0 ABI harnesses and behavioral C11 tests. Try any of these mutations in a scratch branch and watch the grader immediately fail with an exact diagnostic:
1. Re-introduce `#include <sys/sched_aps.h>` → `QNX 8.0 ABI Gate` fails both static scan AND `-D__QNXNTO__=1` compilation.
2. Change `rcvid_t rcvid` to `int rcvid` in `src/qdg_ipc.c` → fails static scan, `-Wconversion -Werror`, AND the 64-bit `0x0000000500001234LL` runtime ABI harness.
3. Pass `PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK` as a separate argument to `procmgr_ability()` → fails the live varargs ABI inspector (`premature PROCMGR_AID_EOL`).

When all `8/8` checks pass (`score: 100`), your v3.0 supervisor is verified ready for QNX SDP 8.0 QEMU and Raspberry Pi 4B/5 deployment!
