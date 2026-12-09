#!/usr/bin/env python3
"""Behavioral Self-Grading Verifier for the QNX 7.x -> QNX OS 8.0 Migration Codelab (`CODELAB.md`).

Replaces naive literal string-grep checks with real compilation, symbol-table
zero-heap inspection, live QNX OS 8.0 ABI/header cross-verification, per-lab C11
behavioral runtime assertions (`--lab 1`..`--lab 5`), and live 2-process fault
injection (`qdg_server` <-> `qdg_client --fault-demo`).
"""
from __future__ import annotations

import json
from pathlib import Path
import re
import socket
import subprocess
import sys

sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from qnx8_abi_check import run_qnx8_abi_verification  # noqa: E402


def _free_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def grade_all_labs() -> dict:
    results = []

    # Gate 0: Strict zero-warning ISO C11 build + 0-heap proof across ALL 4 binaries
    b_proc = subprocess.run(
        ["make", "-B", "all"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    heap_leaks: dict[str, list[str]] = {}
    bins = ("qdg_bench", "test_qdg_unit", "qdg_server", "qdg_client")
    forbidden_syms = {
        "malloc", "_malloc",
        "calloc", "_calloc",
        "realloc", "_realloc",
        "free", "_free",
        "posix_memalign", "_posix_memalign",
        "aligned_alloc", "_aligned_alloc",
    }
    for bname in bins:
        bpath = ROOT / "build" / bname
        if not bpath.exists():
            heap_leaks[bname] = ["MISSING_BINARY"]
            continue
        nm_proc = subprocess.run(["nm", "-u", str(bpath)], capture_output=True, text=True, check=False)
        syms = {line.strip().split()[-1] for line in nm_proc.stdout.splitlines() if line.strip()}
        found = sorted(syms.intersection(forbidden_syms))
        if found:
            heap_leaks[bname] = found

    gate0_ok = (b_proc.returncode == 0 and b_proc.stderr.strip() == "" and len(heap_leaks) == 0)
    results.append({
        "lab": "Gate 0 — Strict ISO C11 Build (-Werror -pedantic) & 0-Heap Proof (4/4 Binaries)",
        "passed": gate0_ok,
        "detail": "0 warnings, 0 heap symbols across qdg_bench/test_qdg_unit/qdg_server/qdg_client"
        if gate0_ok
        else f"build_rc={b_proc.returncode}, stderr={b_proc.stderr.strip()}, heap_leaks={heap_leaks}",
    })

    # Gate 1 (QNX OS 8.0 ABI): Reject removed QNX 7.x APS/Qnet + execute live 64-bit rcvid_t & procmgr_ability ABI harness
    abi = run_qnx8_abi_verification(ROOT)
    results.append({
        "lab": "QNX 8.0 ABI Gate — Zero QNX 7.x APS/Qnet + 64-Bit rcvid_t + procmgr_ability() Varargs",
        "passed": bool(abi["all_passed"]),
        "detail": "QNX8_ABI_HARNESS_OK (0 legacy APIs, 64-bit rcvid_t, ADN_ROOT|NONROOT|DENY|LOCK verified)"
        if abi["all_passed"]
        else json.dumps(abi),
    })

    # Labs 1..5: Real runtime behavioral C11 assertions via test_qdg_unit --lab <N>
    lab_specs = [
        (1, "Lab 1 — 64-Bit rcvid_t, Priority Inheritance, Server EBADMSG CRC & STATE_REPLY Unblock"),
        (2, "Lab 2 — QNX 8.0 SCHED_SPORADIC Budget Demotion, >=10% Reserve & CLOCK_THREAD_CPUTIME_ID"),
        (3, "Lab 3 — CPU Overrun Pulse Watchdog & procmgr_ability() Least-Privilege fork() EPERM"),
        (4, "Lab 4 — Zero-Heap 64B RFC 3720 CRC-32C Frame, _Alignas(64) Ring & Latching SAFE_HALT"),
        (5, "Lab 5 — /dev/detguard Resource Manager & True 2-Process Client/Server Isolation"),
    ]
    unit_bin = str(ROOT / "build" / "test_qdg_unit")
    for lab_num, lab_title in lab_specs:
        proc = subprocess.run(
            [unit_bin, "--lab", str(lab_num)],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        ok = proc.returncode == 0 and "(0 failed)." in proc.stdout
        results.append({
            "lab": lab_title,
            "passed": ok,
            "detail": proc.stdout.strip().splitlines()[-1] if proc.stdout.strip() else proc.stderr.strip(),
        })

    # Final E2E Check: Live 2-process CLI fault injection (qdg_server <-> qdg_client) + qdg_bench --json
    bench_proc = subprocess.run(
        [str(ROOT / "build" / "qdg_bench"), "--json"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    bench = json.loads(bench_proc.stdout) if bench_proc.returncode == 0 else {}

    port = _free_loopback_port()
    srv = subprocess.Popen(
        [str(ROOT / "build" / "qdg_server"), "--port", str(port), "--max-reqs", "10"],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    cli_proc = subprocess.run(
        [str(ROOT / "build" / "qdg_client"), "--port", str(port), "--fault-demo"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        timeout=10,
        check=False,
    )
    srv_out, srv_err = srv.communicate(timeout=10)
    fault_demo = json.loads(cli_proc.stdout) if cli_proc.returncode == 0 else {}
    e2e_ok = (
        bench_proc.returncode == 0
        and bench.get("engine") == "qnx_detguard_v3"
        and bench.get("runtime_heap_allocations") == 0
        and bench.get("sandbox_abilities_locked") is True
        and bench.get("sandbox_fork_denied_eperm") is True
        and cli_proc.returncode == 0
        and srv.returncode == 0
        and fault_demo.get("all_fault_checks_passed") is True
        and fault_demo.get("dev_detguard_telemetry", {}).get("safety_state") == "SAFE_HALT"
    )
    results.append({
        "lab": "Capstone — Live 2-Process /dev/detguard Fault Injection & v3.0 Benchmark Verification",
        "passed": e2e_ok,
        "detail": f"2-proc fault demo PASS (5/5), bench engine={bench.get('engine')}, p50={bench.get('ipc_rtt_p50_ns')}ns"
        if e2e_ok
        else f"cli_rc={cli_proc.returncode}, srv_rc={srv.returncode}, err={cli_proc.stderr} {srv_err} {srv_out}",
    })

    score = int(round(100.0 * sum(1 for r in results if r["passed"]) / len(results)))
    return {
        "version": "3.0.0",
        "score": score,
        "all_passed": score == 100,
        "passed_checks": sum(1 for r in results if r["passed"]),
        "total_checks": len(results),
        "checks": results,
        "bench_summary": bench,
        "two_process_fault_demo": fault_demo,
    }


if __name__ == "__main__":
    rep = grade_all_labs()
    print(json.dumps(rep, indent=2))
    sys.exit(0 if rep["all_passed"] else 1)
