#!/usr/bin/env python3
"""Automated Host, Symbol-Table, QNX OS 8.0 ABI, Multi-Process & Governance Suite for QNX-DeterministicGuard v3.0."""

from __future__ import annotations

import ast
import json
from pathlib import Path
import re
import socket
import subprocess
import sys
import zlib

import pytest

sys.dont_write_bytecode = True

ROOT_DIR = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT_DIR / "build"
BENCH_BIN = BUILD_DIR / "qdg_bench"
UNIT_BIN = BUILD_DIR / "test_qdg_unit"
SERVER_BIN = BUILD_DIR / "qdg_server"
CLIENT_BIN = BUILD_DIR / "qdg_client"
NOTEBOOK_PATH = ROOT_DIR / "QNX8_QEMU_Cloud_Verification_Colab.ipynb"

sys.path.insert(0, str(ROOT_DIR / "scripts"))
from qnx8_abi_check import (  # noqa: E402
    CORE_AND_ENTRY_SRCS,
    check_forbidden_legacy_qnx7_apis,
    run_qnx8_abi_verification,
    strip_c_comments,
)

EMAIL_RE = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
HOME_PATH_RE = re.compile(r"/Users/[A-Za-z0-9._-]+|/home/[A-Za-z0-9._-]+")
SECRET_PATTERNS = [
    re.compile(r"AIza[0-9A-Za-z_-]{35}"),
    re.compile(r"ghp_[0-9A-Za-z]{36}"),
    re.compile(r"sk-[0-9A-Za-z]{32,}"),
]


def _free_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


@pytest.fixture(scope="module", autouse=True)
def compiled_binaries() -> None:
    proc = subprocess.run(
        ["make", "-B", "all"],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, f"Build failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
    assert proc.stderr.strip() == "", f"Compiler emitted warnings/errors:\n{proc.stderr}"


def test_01_strict_clang_werror_zero_warnings_all_11_c_files() -> None:
    proc = subprocess.run(
        [
            "clang",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wshadow",
            "-Wconversion",
            "-O2",
            "-pedantic",
            "-fsyntax-only",
            "-Iinclude",
            *CORE_AND_ENTRY_SRCS,
        ],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, f"Strict clang check failed:\n{proc.stderr}"
    assert proc.stderr == ""


def test_02_qnx_os_8_header_accurate_compile_and_live_abi_harness() -> None:
    """Verify zero legacy QNX 7.x APIs, full -D__QNXNTO__=1 compile, 64-bit rcvid_t & procmgr_ability ABI."""
    assert check_forbidden_legacy_qnx7_apis(ROOT_DIR) == []
    report = run_qnx8_abi_verification(ROOT_DIR)
    assert report["all_passed"] is True, f"QNX OS 8.0 ABI verification failed:\n{json.dumps(report, indent=2)}"
    assert report["qnx8_syntax_rc"] == 0
    assert report["qnx8_syntax_stderr"] == ""
    assert report["abi_harness_passed"] is True
    assert "QNX8_ABI_HARNESS_OK" in report["abi_harness_stdout"]


def test_03_qnx_priority_inheritance_and_64bit_rcvid_unblock_preserved() -> None:
    ipc_src = strip_c_comments((ROOT_DIR / "src" / "qdg_ipc.c").read_text(encoding="utf-8"))
    assert "_NTO_CHF_FIXED_PRIORITY" not in ipc_src
    assert "_NTO_CHF_UNBLOCK" in ipc_src
    assert "_NTO_CHF_DISCONNECT" in ipc_src
    assert "_PULSE_CODE_UNBLOCK" in ipc_src
    assert "rcvid_t rcvid = MsgReceive" in ipc_src
    assert "MsgError(unblock_rcvid, -1)" in ipc_src
    assert "ND_LOCAL_NODE" not in ipc_src


def test_04_symbol_table_proves_zero_dynamic_heap_across_all_4_binaries() -> None:
    forbidden = {
        "malloc", "_malloc",
        "calloc", "_calloc",
        "realloc", "_realloc",
        "free", "_free",
        "posix_memalign", "_posix_memalign",
        "aligned_alloc", "_aligned_alloc",
    }
    for binary in (BENCH_BIN, UNIT_BIN, SERVER_BIN, CLIENT_BIN):
        assert binary.exists(), f"Missing binary: {binary}"
        nm_proc = subprocess.run(
            ["nm", "-u", str(binary)],
            capture_output=True,
            text=True,
            check=True,
        )
        symbols = {line.strip().split()[-1] for line in nm_proc.stdout.splitlines() if line.strip()}
        leaked = symbols.intersection(forbidden)
        assert not leaked, f"Dynamic heap symbol(s) found in {binary.name}: {sorted(leaked)}"


def test_05_c_sources_contain_zero_heap_calls_and_zero_busy_spins() -> None:
    alloc_re = re.compile(r"\b(malloc|calloc|realloc|free|aligned_alloc|posix_memalign)\s*\(")
    empty_spin_re = re.compile(r"while\s*\([^)]*\)\s*\{\s*\}")
    for c_file in sorted((ROOT_DIR / "src").glob("*.c")):
        code = strip_c_comments(c_file.read_text(encoding="utf-8"))
        assert alloc_re.search(code) is None, f"Forbidden heap call in {c_file.name}"
        assert empty_spin_re.search(code) is None, f"Busy-spin loop found in {c_file.name}"


def test_06_c11_unit_and_multiprocess_suite_9_of_9_pass() -> None:
    proc = subprocess.run([str(UNIT_BIN)], cwd=ROOT_DIR, capture_output=True, text=True, check=True)
    assert "Summary: 9/9 C11 test suites passed (0 failed)." in proc.stdout


def test_07_behavioral_codelab_grader_scores_100() -> None:
    proc = subprocess.run(
        [sys.executable, str(ROOT_DIR / "scripts" / "run_codelab_grader.py")],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        check=True,
    )
    report = json.loads(proc.stdout)
    assert report["version"] == "3.0.0"
    assert report["score"] == 100
    assert report["all_passed"] is True
    assert report["passed_checks"] == report["total_checks"] == 8


def test_08_benchmark_cli_v3_json_schema_and_live_qnx8_modules() -> None:
    proc = subprocess.run(
        [str(BENCH_BIN), "--json"], cwd=ROOT_DIR, capture_output=True, text=True, check=True
    )
    data = json.loads(proc.stdout)
    assert data["engine"] == "qnx_detguard_v3"
    assert data["version"] == "3.0.0"
    assert data["is_native_qnx_neutrino_target"] is False
    assert data["execution_backend"].startswith("posix-host-fallback-")
    assert data["runtime_heap_allocations"] == 0
    assert data["rcvid_bits"] == 64
    assert data["frame_wire_bytes"] == 64
    assert data["rfc3720_crc32c_check_hex"] == "0xE3069283"
    assert data["scheduler_policy"] == "SCHED_SPORADIC"
    assert data["system_reserve_pct"] >= 10
    assert data["sandbox_abilities_locked"] is True
    assert data["sandbox_enforcement_mode"] == "posix-host-capability-twin"
    assert data["sandbox_fork_denied_eperm"] is True
    assert data["ipc_rendezvous_rounds"] == 4096
    assert data["spsc_ring_verified_frames"] == 50000
    assert data["watchdog_final_state"] == "NOMINAL"
    assert 0 < data["ipc_rtt_p50_ns"] <= data["ipc_rtt_p99_ns"] <= data["ipc_rtt_max_ns"]
    assert data["spsc_ring_elapsed_ns"] > 0


def test_09_benchmark_cli_human_readable_v3_output() -> None:
    proc = subprocess.run([str(BENCH_BIN)], cwd=ROOT_DIR, capture_output=True, text=True, check=True)
    assert "QNX-DeterministicGuard v3.0.0" in proc.stdout
    assert "0xE3069283" in proc.stdout
    assert "64-bit" in proc.stdout
    assert "SCHED_SPORADIC" in proc.stdout
    assert "fork_EPERM=true" in proc.stdout


def test_10_live_two_process_server_client_fault_injection() -> None:
    port = _free_loopback_port()
    srv = subprocess.Popen(
        [str(SERVER_BIN), "--port", str(port), "--max-reqs", "10"],
        cwd=ROOT_DIR,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    cli = subprocess.run(
        [str(CLIENT_BIN), "--port", str(port), "--fault-demo"],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        timeout=10,
        check=True,
    )
    srv_out, srv_err = srv.communicate(timeout=10)
    assert srv.returncode == 0, f"qdg_server failed: {srv_err}"
    result = json.loads(cli.stdout)
    assert result["all_fault_checks_passed"] is True
    assert result["step1_nominal_frame_ok"] is True
    assert result["step2_corrupt_crc_ebadmsg"] is True
    assert result["step3_sporadic_budget_overrun"] is True
    assert result["step4_sandbox_fork_eperm"] is True
    assert result["step5_deadline_miss_safe_halt"] is True
    tel = result["dev_detguard_telemetry"]
    assert tel["device"] == "/dev/detguard"
    assert tel["safety_state"] == "SAFE_HALT"
    assert tel["crc_rejected"] == 1
    assert tel["sporadic_throttles"] >= 1
    assert tel["sandbox_locked"] is True
    assert tel["sandbox_enforcement_mode"] == "posix-host-capability-twin"
    assert tel["fork_denials_eperm"] >= 1
    assert json.loads(srv_out)["safety_state"] == "SAFE_HALT"


def test_11_independent_python_crc32c_cross_verification() -> None:
    def py_crc32c(payload: bytes) -> int:
        crc = 0xFFFFFFFF
        for b in payload:
            crc ^= b
            for _ in range(8):
                crc = (crc >> 1) ^ (0x82F63B78 if (crc & 1) else 0)
        return crc ^ 0xFFFFFFFF

    assert py_crc32c(b"123456789") == 0xE3069283
    assert py_crc32c(b"\x00" * 32) == 0x8A9136AA
    assert py_crc32c(b"\xff" * 32) == 0x62A8AB43
    assert py_crc32c(bytes(range(32))) == 0x46DD794E
    assert py_crc32c(b"123456789") != (zlib.crc32(b"123456789") & 0xFFFFFFFF)


def test_12_makefile_qnx_sdp8_qcc_targets_build_all_4_binaries_with_c11() -> None:
    for target, flag, suffix in (
        ("qnx-x86_64", "-Vgcc_ntox86_64", "nto_x86_64"),
        ("qnx-aarch64", "-Vgcc_ntoaarch64le", "nto_aarch64le"),
    ):
        proc = subprocess.run(
            ["make", "-n", target],
            cwd=ROOT_DIR,
            capture_output=True,
            text=True,
            check=True,
        )
        assert "qcc" in proc.stdout
        assert flag in proc.stdout
        assert "-std=c11" in proc.stdout
        assert "-D_QNX_SOURCE=1" in proc.stdout
        assert "-Werror" in proc.stdout
        for prefix in ("qdg_bench", "test_qdg_unit", "qdg_server", "qdg_client"):
            assert f"{prefix}_{suffix}" in proc.stdout


def test_13_colab_notebook_valid_git_clone_no_rmtree_and_runtime_unassign() -> None:
    raw = NOTEBOOK_PATH.read_text(encoding="utf-8")
    assert "git" in raw and "clone" in raw
    assert "QDG_REPO_URL" in raw
    assert "ValueError" in raw
    assert "qnx-deterministic-guard/qnx-deterministic-guard-v3" not in raw
    assert "shutil.rmtree" not in raw
    assert "rm -rf" not in raw
    assert "qnx_everywhere_v2_bundle.zip" not in raw
    assert "qemu-system-x86_64" in raw
    assert "nm" in raw

    nb = json.loads(raw)
    assert nb["nbformat"] == 4
    code_cells = [c for c in nb["cells"] if c["cell_type"] == "code"]
    assert len(code_cells) >= 2
    found_finally_unassign = False
    for cell in code_cells:
        tree = ast.parse("".join(cell["source"]))
        for node in ast.walk(tree):
            if isinstance(node, ast.Try) and node.finalbody:
                finally_dump = ast.dump(ast.Module(body=node.finalbody, type_ignores=[]))
                if "unassign" in finally_dump:
                    found_finally_unassign = True
    assert found_finally_unassign, "Notebook must call runtime.unassign() inside a finally: block"


def test_14_version_unity_v3_and_zero_destructive_commands() -> None:
    makefile = (ROOT_DIR / "Makefile").read_text(encoding="utf-8")
    assert "rm -rf" not in makefile
    gitignore = (ROOT_DIR / ".gitignore").read_text(encoding="utf-8")
    assert "build/" in gitignore

    for rel in (
        "README.md",
        "CODELAB.md",
        "DEVPOST_SUBMISSION_PACK.md",
        "Makefile",
        "include/qnx_detguard.h",
        "QNX8_QEMU_Cloud_Verification_Colab.ipynb",
    ):
        text = (ROOT_DIR / rel).read_text(encoding="utf-8")
        assert "qnx_detguard_v2" not in text, f"Stale v2 identifier in {rel}"
        assert "v2.0" not in text, f"Stale v2.0 label in {rel}"


def test_15_required_devpost_deliverables_and_honest_provenance() -> None:
    for rel in (
        "LICENSE",
        "Makefile",
        "README.md",
        "CODELAB.md",
        "DEVPOST_SUBMISSION_PACK.md",
        "QNX8_QEMU_Cloud_Verification_Colab.ipynb",
        "include/qnx_detguard.h",
        "src/qdg_sched_sandbox.c",
        "src/qdg_resmgr.c",
        "src/qdg_server.c",
        "src/qdg_client.c",
        "scripts/qnx8_abi_check.py",
        "scripts/run_codelab_grader.py",
    ):
        p = ROOT_DIR / rel
        assert p.exists() and p.stat().st_size > 100, f"Missing or empty deliverable: {rel}"

    pack_md = (ROOT_DIR / "DEVPOST_SUBMISSION_PACK.md").read_text(encoding="utf-8")
    assert "2026-12-15" in pack_md
    assert "qnx.devpost.com" in pack_md
    assert "is_native_qnx_neutrino_target: false" in pack_md
    assert "No native QNX hardware latency numbers are claimed in host-only runs" in pack_md


def test_16_zero_pii_emails_home_paths_or_secrets_in_repository() -> None:
    for path in ROOT_DIR.rglob("*"):
        if not path.is_file() or "build" in path.parts or ".pytest_cache" in path.parts or ".git" in path.parts:
            continue
        if path.suffix in {".o", ".out", ".pyc", ".mp4", ".png", ".jpg", ".aiff", ".wav", ".m4a"}:
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        emails = EMAIL_RE.findall(text)
        assert not emails, f"Plaintext email pattern found in {path.relative_to(ROOT_DIR)}: {emails}"
        home_hits = HOME_PATH_RE.findall(text)
        assert not home_hits, f"Local home path found in {path.relative_to(ROOT_DIR)}: {home_hits}"
        for pat in SECRET_PATTERNS:
            assert pat.search(text) is None, f"Secret pattern found in {path.relative_to(ROOT_DIR)}"


def test_17_repository_source_footprint_strictly_under_2mb() -> None:
    source_bytes = sum(
        p.stat().st_size
        for p in ROOT_DIR.rglob("*")
        if p.is_file()
        and ".pytest_cache" not in p.parts
        and "build" not in p.parts
        and "demo" not in p.parts
        and ".git" not in p.parts
    )
    assert source_bytes < 2 * 1024 * 1024, f"Source footprint too large: {source_bytes} bytes"
    demo_mp4 = ROOT_DIR / "demo" / "qnx_v3_championship_demo.mp4"
    if demo_mp4.exists():
        assert demo_mp4.stat().st_size < 25 * 1024 * 1024, (
            f"Demo video exceeds 25 MB: {demo_mp4.stat().st_size} bytes"
        )
