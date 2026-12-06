#!/usr/bin/env python3
"""Interactive Self-Grading Verifier for the 6-Lab QNX SDP 8.0 Codelab (`CODELAB.md`)."""
from __future__ import annotations

import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def grade_all_labs() -> dict:
    results = []

    # Lab 0 & 4: Zero-warning ISO C11 build + zero dynamic heap symbols
    b_proc = subprocess.run(["make", "clean", "all"], cwd=ROOT, capture_output=True, text=True, check=False)
    nm_proc = subprocess.run(["nm", "-u", str(ROOT / "build" / "qdg_bench")], capture_output=True, text=True, check=False)
    heap_syms = set(re.findall(r"\b_?(malloc|calloc|realloc|free)\b", nm_proc.stdout))
    results.append({
        "lab": "Lab 0 & 4 — Zero-Warning C11 Build & 0-Heap Binary Proof",
        "passed": b_proc.returncode == 0 and b_proc.stderr.strip() == "" and len(heap_syms) == 0,
    })

    # Lab 1 & 2 & 3: QNX Priority Inheritance + _PULSE_CODE_UNBLOCK + Pulse Ordering
    ipc_code = re.sub(r"/\*.*?\*/", "", (ROOT / "src" / "qdg_ipc.c").read_text(encoding="utf-8"), flags=re.S)
    ipc_ok = (
        "_NTO_CHF_FIXED_PRIORITY" not in ipc_code
        and "_NTO_CHF_UNBLOCK" in ipc_code
        and "_PULSE_CODE_UNBLOCK" in ipc_code
        and "MsgSendPulse" in ipc_code
    )
    results.append({
        "lab": "Lab 1-3 — Priority Inheritance, STATE_REPLY Unblock & MsgSendPulse DAG",
        "passed": ipc_ok,
    })

    # Lab 5: QNX 8.0 Adaptive Partitioning (APS) & procmgr_ability Lockdown
    aps_code = (ROOT / "src" / "qdg_aps_sandbox.c").read_text(encoding="utf-8")
    aps_ok = "SCHED_APS_CREATE_PARTITION" in aps_code and "procmgr_ability" in aps_code
    results.append({
        "lab": "Lab 5 — QNX 8.0 APS Partitioning & procmgr_ability Least-Privilege Lock",
        "passed": aps_ok,
    })

    # Lab 6: Execute all 7 C11 Unit, Concurrency & Fault-Injection Suites + Benchmark JSON
    u_proc = subprocess.run([str(ROOT / "build" / "test_qdg_unit")], cwd=ROOT, capture_output=True, text=True, check=False)
    j_proc = subprocess.run([str(ROOT / "build" / "qdg_bench"), "--json"], cwd=ROOT, capture_output=True, text=True, check=False)
    bench = json.loads(j_proc.stdout) if j_proc.returncode == 0 else {}
    c11_ok = (
        u_proc.returncode == 0
        and "7/7 C11 test suites passed (0 failed)." in u_proc.stdout
        and bench.get("runtime_heap_allocations") == 0
    )
    results.append({
        "lab": "Lab 6 — 7/7 C11 Fault-Injection Suites & 50k Lock-Free SPSC Benchmark",
        "passed": c11_ok,
    })

    score = int(round(100.0 * sum(1 for r in results if r["passed"]) / len(results)))
    return {"score": score, "all_passed": score == 100, "checks": results, "bench_summary": bench}


if __name__ == "__main__":
    rep = grade_all_labs()
    print(json.dumps(rep, indent=2))
    sys.exit(0 if rep["all_passed"] else 1)
