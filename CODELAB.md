# Hands-On QNX SDP 8.0 Engineering Codelab: Zero-Allocation Deterministic Microkernel IPC, Adaptive Partitioning & Least-Privilege Safety Systems

**Target Bonus Track**: QNX Global Hackathon 2026 — *Best Codelab or Tutorial (`$3,500`)* & *Best Use of QNX-Specific Technologies (`$3,500`)*  
**Estimated Completion Time**: 45 Minutes (6 Interactive Labs + Automated Self-Grading Lab Verifier)  
**Hardware Required**: **None!** Runs natively on **QNX SDP 8.0 inside QEMU (`mkqnximage --run`)**, Raspberry Pi 4B/5, or any `macOS` / `Linux` laptop via our cycle-accurate POSIX rendezvous twin.

---

## Learning Objectives

By completing all 6 labs in this codelab, you will build, inspect, and mathematically verify a safety-critical real-time C11 supervisor for **QNX Neutrino 8.0** that eliminates the five deadliest embedded OS failure modes:

```
┌─────────────────────────────────────────────────────────────────────────────────┐
│                 5 REAL-TIME FAILURE MODES ELIMINATED IN THIS CODELAB            │
├───────┬─────────────────────────────────────┬───────────────────────────────────┤
│ Lab 1 │ Priority Inversion on IPC Channels  │ Omit _NTO_CHF_FIXED_PRIORITY      │
│ Lab 2 │ Stranded Clients in STATE_REPLY     │ _NTO_CHF_UNBLOCK + MsgError()     │
│ Lab 3 │ Mutual MsgSend() Deadly Embrace     │ Upward 8B MsgSendPulse() DAG      │
│ Lab 4 │ Heap Jitter & False Cache Sharing   │ 0-malloc 64B _Alignas(64) Ring    │
│ Lab 5 │ Runaway Thread Starving System/AEB  │ QNX APS Budget + procmgr_ability  │
└───────┴─────────────────────────────────────┴───────────────────────────────────┘
```

At any point, run the **Automated Codelab Grader** to check your environment and verify all 6 labs:
```bash
python3 scripts/run_codelab_grader.py
```

---

## Lab 0: Booting QNX SDP 8.0 on QEMU (Zero Hardware) & Host Setup (5 min)

### Option A: Native QNX SDP 8.0 inside QEMU (`x86_64` or `aarch64le`)
1. Claim your free non-commercial **QNX Everywhere** license on `qnx.com` and install **QNX SDP 8.0** via QNX Software Center.
2. Source the QNX compiler toolchain (`qcc`) and boot a local QEMU virtual target:
   ```bash
   source ~/qnx800/qnxsdp-env.sh
   mkdir -p ~/qnx_qemu_ws && cd ~/qnx_qemu_ws
   mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub
   mkqnximage --run
   ```
3. Cross-compile `qnx_detguard` with zero warnings and copy the binary to QEMU:
   ```bash
   make qnx-x86_64
   scp -o User=root build/qdg_bench_nto_x86_64 <qemu-ip>:/tmp/qdg_bench
   ssh root@<qemu-ip> "/tmp/qdg_bench --json"
   ```

### Option B: Instant Host POSIX Twin (`macOS` / `Linux` CI)
No SDP installed yet? Compile and run the exact ISO C11 state machines locally in `< 1` second:
```bash
make clean test
```

---

## Lab 1: Preserving Microkernel Priority Inheritance on `MsgSend()` (8 min)

### Why Linux Porting Habits Break QNX Determinism
In QNX Neutrino 8.0, synchronous message passing (`MsgSend -> MsgReceive -> MsgReply`) automatically transfers the client's scheduling priority to the server thread **by default**. If an Autonomous Emergency Braking (`AEB`, priority `63`) client sends a brake command to a Sensor Fusion server idling at priority `10`, the microkernel immediately boosts the server to priority `63` so a priority `25` telemetry logger cannot preempt it.

**The Trap**: Developers frequently copy `ChannelCreate(_NTO_CHF_FIXED_PRIORITY)` from legacy snippets without realizing **`_NTO_CHF_FIXED_PRIORITY` disables priority inheritance!**

```
BROKEN (_NTO_CHF_FIXED_PRIORITY set):
  AEB (prio 63) ──MsgSend──► SensorServer stays at prio 10 ◄── PREEMPTED by Logger (prio 25)!

CORRECT (src/qdg_ipc.c):
  AEB (prio 63) ──MsgSend──► SensorServer boosted to prio 63 ──► Deterministic 185 us reply!
```

### Hands-On Verification (`src/qdg_ipc.c`)
Inspect `qdg_ipc_channel_init()` in `src/qdg_ipc.c`:
```c
/* Deliberately omit _NTO_CHF_FIXED_PRIORITY so QNX boosts server priority to client! */
const unsigned flags = _NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT | _NTO_CHF_PRIVATE;
ch->chid = ChannelCreate(flags);
```

---

## Lab 2: Unblocking Timed-Out Clients from `STATE_REPLY` (8 min)

### Understanding `STATE_SEND` vs. `STATE_REPLY`
When a client arms `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, ...)`:
- If the server has **not** called `MsgReceive()` yet (`STATE_SEND`), the kernel unblocks the client automatically when the timer fires.
- If the server **already** called `MsgReceive()` (`STATE_REPLY`), the server holds the client's `rcvid`! To prevent memory corruption while the server might still write into the client's reply buffer, QNX sends a kernel pulse `_PULSE_CODE_UNBLOCK` to the server instead of yanking the client out unilaterally.

**Mandatory Server Contract (`src/qdg_ipc.c`)**:
```c
if (rcvid == 0 && buf.pulse.code == _PULSE_CODE_UNBLOCK) {
    /* Release the timed-out client cleanly from STATE_REPLY */
    (void)MsgError(buf.pulse.value.sival_int, ETIMEDOUT);
    atomic_fetch_add_explicit(&ch->client_unblocks, 1ULL, memory_order_relaxed);
}
```
Our C11 test `test_ipc_priority_pulses_crc_and_timeout_unblock` injects a `40 ms` server stall against an `8 ms` client timeout and proves the client unblocks in `8 ms` with `QDG_ERR_TIMEOUT` while keeping the channel healthy for subsequent messages!

---

## Lab 3: Eliminating `MsgSend` Deadlocks via 8-Byte Priority Pulses (7 min)

If `WatchdogSupervisor` calls `MsgSend()` to `ActuatorDriver` at the same microsecond `ActuatorDriver` calls `MsgSend()` to `WatchdogSupervisor`, **both threads block forever in `STATE_SEND`**.

**The QNX Architectural Rule**:
- **Downward requests** (`Client -> Server`) use synchronous `MsgSend()`.
- **Upward notifications / heartbeats / interrupts** (`Driver -> Supervisor`) use non-blocking 8-byte **`MsgSendPulse(coid, priority, code, value)`**, which queues inside the kernel by priority (`63` delivered ahead of `25` ahead of `10`) and returns immediately without blocking the sender!

---

## Lab 4: Zero-Heap 64-Byte Cache-Line Ring & Castagnoli CRC-32C (8 min)

Dynamic heap allocation (`malloc`/`free`) introduces unbounded latency spikes and page faults in hard real-time loops. Every structure in `include/qnx_detguard.h` is statically bounded:
1. **Exact 1-Cache-Line Wire Frame**: `_Static_assert(sizeof(qdg_frame_t) == 64U)` packs header, monotonic `CLOCK_MONOTONIC` nanosecond timestamp, 28-byte payload, and **RFC 3720 Castagnoli CRC-32C (`0x1EDC6F41`)** into exactly 64 bytes.
2. **False-Sharing Elimination**: `qdg_ring_t` places producer `head` and consumer `tail` `atomic_size_t` indices on separate `_Alignas(64)` cache lines so SMP cores (`x86_64` or Raspberry Pi 5 `Cortex-A76`) never bounce a shared MESI cache line.
3. **Prove Zero Heap Symbols Yourself**:
   ```bash
   nm -u build/qdg_bench | grep -E "malloc|calloc|realloc|free" || echo "0 HEAP ALLOCATORS!"
   ```

---

## Lab 5: QNX 8.0 Adaptive Partitioning (`APS`) & `procmgr_ability()` Lockdown (9 min)

Even with priority inheritance, a runaway `while(1)` bug inside a high-priority thread can starve `procnto` or network drivers unless contained by the **QNX Adaptive Partitioning Thread Scheduler (`APS`)** and **Process Manager Abilities (`procmgr_ability`)** (`src/qdg_aps_sandbox.c`):

1. **System Partition Reserve (`>= 10%`)**: `qdg_aps_create_partition()` enforces `system_remaining_pct >= 10%` across up to 8 QNX APS partitions (`Safety_AEB = 55%`, `Cockpit_HMI = 30%`, `System = 15%`), calling `SchedCtl(SCHED_APS_CREATE_PARTITION, ...)` natively on QNX 8.0.
2. **Critical Budget Bankruptcy Detection**: `qdg_aps_account_slice()` tracks `critical_used_ns` per `100 ms` averaging window; exceeding `critical_budget_ms` (`8 ms`) immediately latches `bankrupt_latched = true` so the supervisor transitions to `QDG_STATE_SAFE_HALT`.
3. **Permanent Least-Privilege Drop**: Before entering the cyclic control loop, `qdg_sandbox_lock_least_privilege()` invokes:
   ```c
   procmgr_ability(0,
       PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK,
       PROCMGR_AID_FORK, PROCMGR_AID_SPAWN, PROCMGR_AID_MEM_PHYS, PROCMGR_AID_IO,
       PROCMGR_AID_EOL);
   ```
   Even if a parser bug were exploited, the process is kernel-locked (`PROCMGR_AOP_LOCK`) from spawning shells or mapping raw physical memory!

---

## Final Checkpoint: Run the Automated 6-Lab Self-Grader
```bash
python3 scripts/run_codelab_grader.py
```
When all `6/6` labs pass (`100/100` score), your build is verified ready for QNX SDP 8.0 QEMU & Raspberry Pi 5 deployment!
