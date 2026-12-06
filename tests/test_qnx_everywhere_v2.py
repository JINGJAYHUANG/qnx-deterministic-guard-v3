#!/usr/bin/env python3
"""Automated Host, Symbol-Table, Cross-Target & Governance Verification Suite for QNX-DeterministicGuard v2.0."""

from __future__ import annotations

import ast
import json
from pathlib import Path
import re
import subprocess
import sys
import zlib

import pytest

sys.dont_write_bytecode = True

ROOT_DIR = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT_DIR / "build"
BENCH_BIN = BUILD_DIR / "qdg_bench"
UNIT_BIN = BUILD_DIR / "test_qdg_unit"
NOTEBOOK_PATH = ROOT_DIR / "QNX8_QEMU_Cloud_Verification_Colab.ipynb"

EMAIL_RE = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
SECRET_PATTERNS = [
    re.compile(r"AIza[0-9A-Za-z_-]{35}"),
    re.compile(r"ghp_[0-9A-Za-z]{36}"),
    re.compile(r"sk-[0-9A-Za-z]{32,}"),
]


@pytest.fixture(scope="module", autouse=True)
def compiled_binaries() -> None:
    proc = subprocess.run(
        ["make", "clean", "all"],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, f"Build failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
    assert proc.stderr.strip() == "", f"Compiler emitted warnings/errors:\n{proc.stderr}"


def test_01_strict_clang_werror_zero_warnings() -> None:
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
            "src/qdg_clock.c",
            "src/qdg_crc32c.c",
            "src/qdg_ring.c",
            "src/qdg_ipc.c",
            "src/qdg_watchdog.c",
            "src/qdg_aps_sandbox.c",
            "src/qdg_main.c",
            "tests/test_qdg_unit.c",
        ],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, f"Strict clang check failed:\n{proc.stderr}"
    assert proc.stderr == ""


def test_02_native_qnx_neutrino_branch_compiles_cleanly_with_stub_headers(tmp_path: Path) -> None:
    """Verify the `#if defined(__QNXNTO__)` native QNX 8.0 IPC code path compiles with 0 warnings."""
    sys_dir = tmp_path / "sys"
    sys_dir.mkdir(parents=True, exist_ok=True)

    (sys_dir / "netmgr.h").write_text(
        "#ifndef _SYS_NETMGR_H\n#define _SYS_NETMGR_H\n#define ND_LOCAL_NODE 0\n#endif\n",
        encoding="utf-8",
    )
    (sys_dir / "syspage.h").write_text(
        "#ifndef _SYS_SYSPAGE_H\n#define _SYS_SYSPAGE_H\n#endif\n",
        encoding="utf-8",
    )
    (sys_dir / "sched_aps.h").write_text(
        """#ifndef _SYS_SCHED_APS_H
#define _SYS_SCHED_APS_H
#include <stdint.h>
#define SCHED_APS_CREATE_PARTITION 1
typedef struct { char *name; uint8_t budget_percent; int16_t critical_budget_ms; int16_t id; } sched_aps_create_parms;
int SchedCtl(int cmd, void *data, int length);
#endif
""",
        encoding="utf-8",
    )
    (sys_dir / "procmgr.h").write_text(
        """#ifndef _SYS_PROCMGR_H
#define _SYS_PROCMGR_H
#define PROCMGR_ADN_NONROOT 0x0002U
#define PROCMGR_AOP_DENY    0x0010U
#define PROCMGR_AOP_LOCK    0x0080U
#define PROCMGR_AID_FORK    1
#define PROCMGR_AID_SPAWN   2
#define PROCMGR_AID_MEM_PHYS 3
#define PROCMGR_AID_IO      4
#define PROCMGR_AID_EOL     0
int procmgr_ability(int pid, unsigned ability, ...);
#endif
""",
        encoding="utf-8",
    )
    (sys_dir / "neutrino.h").write_text(
        """#ifndef _SYS_NEUTRINO_H
#define _SYS_NEUTRINO_H
#include <stdint.h>
#include <stddef.h>
#include <signal.h>

#define _NTO_CHF_UNBLOCK     0x0001U
#define _NTO_CHF_DISCONNECT  0x0002U
#define _NTO_CHF_PRIVATE     0x0040U
#define _NTO_SIDE_CHANNEL    0x40000000
#define _NTO_TIMEOUT_SEND    0x00000010U
#define _NTO_TIMEOUT_REPLY   0x00000020U
#define _NTO_TIMEOUT_RECEIVE 0x00000004U
#define _PULSE_CODE_UNBLOCK    (-32)
#define _PULSE_CODE_DISCONNECT (-33)

struct _pulse {
    uint16_t type;
    uint16_t subtype;
    int8_t   code;
    uint8_t  zero[3];
    union sigval value;
    int32_t  scoid;
};

struct _msg_info {
    uint32_t nd;
    int32_t  pid;
    int32_t  chid;
    int32_t  scoid;
    int32_t  coid;
    int32_t  priority;
};

#define SIGEV_UNBLOCK_INIT(e) ((void)(e))

int ChannelCreate(unsigned flags);
int ChannelDestroy(int chid);
int ConnectAttach(uint32_t nd, int pid, int chid, unsigned index, int flags);
int ConnectDetach(int coid);
long MsgSend(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes);
int MsgSendPulse(int coid, int priority, int code, int value);
int MsgReceive(int chid, void *msg, size_t bytes, struct _msg_info *info);
int MsgReply(int rcvid, long status, const void *msg, size_t bytes);
int MsgError(int rcvid, int error);
int TimerTimeout(int id, int flags, const struct sigevent *notify, const uint64_t *ntime, uint64_t *otime);
#endif
""",
        encoding="utf-8",
    )

    proc = subprocess.run(
        [
            "clang",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O2",
            "-pedantic",
            "-fsyntax-only",
            "-D__QNXNTO__=1",
            f"-I{tmp_path}",
            "-Iinclude",
            "src/qdg_clock.c",
            "src/qdg_crc32c.c",
            "src/qdg_ring.c",
            "src/qdg_ipc.c",
            "src/qdg_watchdog.c",
            "src/qdg_aps_sandbox.c",
            "src/qdg_main.c",
        ],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, f"__QNXNTO__ native code path failed compile check:\n{proc.stderr}"
    assert proc.stderr == ""


def test_03_qnx_priority_inheritance_preserved_no_fixed_priority_flag() -> None:
    ipc_src = (ROOT_DIR / "src" / "qdg_ipc.c").read_text(encoding="utf-8")
    # Strip comments before checking for _NTO_CHF_FIXED_PRIORITY
    code_only = re.sub(r"/\*.*?\*/", "", ipc_src, flags=re.DOTALL)
    code_only = re.sub(r"//.*", "", code_only)
    assert "_NTO_CHF_FIXED_PRIORITY" not in code_only
    assert "_NTO_CHF_UNBLOCK" in code_only
    assert "_NTO_CHF_DISCONNECT" in code_only
    assert "_PULSE_CODE_UNBLOCK" in code_only


def test_04_symbol_table_proves_zero_dynamic_heap_allocations() -> None:
    for binary in (BENCH_BIN, UNIT_BIN):
        nm_proc = subprocess.run(
            ["nm", "-u", str(binary)],
            capture_output=True,
            text=True,
            check=True,
        )
        symbols = {line.strip().split()[-1] for line in nm_proc.stdout.splitlines() if line.strip()}
        forbidden = {
            "malloc", "_malloc",
            "calloc", "_calloc",
            "realloc", "_realloc",
            "free", "_free",
            "posix_memalign", "_posix_memalign",
            "aligned_alloc", "_aligned_alloc",
        }
        leaked = symbols.intersection(forbidden)
        assert not leaked, f"Dynamic heap symbol(s) found in {binary.name}: {sorted(leaked)}"


def test_05_c_sources_contain_zero_heap_calls() -> None:
    alloc_re = re.compile(r"\b(malloc|calloc|realloc|free|aligned_alloc|posix_memalign)\s*\(")
    for c_file in sorted((ROOT_DIR / "src").glob("*.c")):
        code = re.sub(r"/\*.*?\*/", "", c_file.read_text(encoding="utf-8"), flags=re.DOTALL)
        assert alloc_re.search(code) is None, f"Forbidden heap call in {c_file.name}"


def test_06_c11_unit_test_suite_100_percent_pass() -> None:
    proc = subprocess.run([str(UNIT_BIN)], cwd=ROOT_DIR, capture_output=True, text=True, check=True)
    assert "Summary: 7/7 C11 test suites passed (0 failed)." in proc.stdout


def test_06b_interactive_codelab_self_grader_scores_100() -> None:
    proc = subprocess.run(
        [sys.executable, str(ROOT_DIR / "scripts" / "run_codelab_grader.py")],
        cwd=ROOT_DIR,
        capture_output=True,
        text=True,
        check=True,
    )
    report = json.loads(proc.stdout)
    assert report["score"] == 100
    assert report["all_passed"] is True


def test_07_benchmark_cli_json_schema_and_honest_backend_flag() -> None:
    proc = subprocess.run(
        [str(BENCH_BIN), "--json"], cwd=ROOT_DIR, capture_output=True, text=True, check=True
    )
    data = json.loads(proc.stdout)
    assert data["engine"] == "qnx_detguard_v2"
    assert data["is_native_qnx_neutrino_target"] is False
    assert data["execution_backend"].startswith("posix-host-fallback-")
    assert data["runtime_heap_allocations"] == 0
    assert data["frame_wire_bytes"] == 64
    assert data["rfc3720_crc32c_check_hex"] == "0xE3069283"
    assert data["ipc_rendezvous_rounds"] == 4096
    assert data["spsc_ring_verified_frames"] == 50000
    assert data["watchdog_final_state"] == "NOMINAL"
    assert 0 < data["ipc_rtt_p50_ns"] <= data["ipc_rtt_p99_ns"] <= data["ipc_rtt_max_ns"]
    assert data["spsc_ring_elapsed_ns"] > 0


def test_08_benchmark_cli_human_readable_mode() -> None:
    proc = subprocess.run([str(BENCH_BIN)], cwd=ROOT_DIR, capture_output=True, text=True, check=True)
    assert "QNX-DeterministicGuard v2.0" in proc.stdout
    assert "0xE3069283" in proc.stdout
    assert "Watchdog Final State          : NOMINAL" in proc.stdout


def test_09_independent_python_crc32c_cross_verification() -> None:
    """Cross-verify RFC 3720 Castagnoli CRC-32C in pure Python bit-by-bit against C engine output."""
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
    # Ensure CRC-32C differs from IEEE 802.3 zlib.crc32
    assert py_crc32c(b"123456789") != (zlib.crc32(b"123456789") & 0xFFFFFFFF)


def test_10_makefile_has_qnx_sdp8_qcc_x86_64_and_aarch64_targets() -> None:
    makefile = (ROOT_DIR / "Makefile").read_text(encoding="utf-8")
    assert "qnx-x86_64:" in makefile
    assert "-Vgcc_ntox86_64" in makefile
    assert "qnx-aarch64:" in makefile
    assert "-Vgcc_ntoaarch64le" in makefile


def test_11_makefile_dry_run_qcc_commands() -> None:
    for target, flag in (("qnx-x86_64", "-Vgcc_ntox86_64"), ("qnx-aarch64", "-Vgcc_ntoaarch64le")):
        proc = subprocess.run(
            ["make", "-n", target],
            cwd=ROOT_DIR,
            capture_output=True,
            text=True,
            check=True,
        )
        assert "qcc" in proc.stdout
        assert flag in proc.stdout
        assert "-Werror" in proc.stdout


def test_12_colab_notebook_valid_nbformat_and_syntax() -> None:
    nb = json.loads(NOTEBOOK_PATH.read_text(encoding="utf-8"))
    assert nb["nbformat"] == 4
    code_cells = [c for c in nb["cells"] if c["cell_type"] == "code"]
    assert len(code_cells) >= 2
    for cell in code_cells:
        src = "".join(cell["source"])
        ast.parse(src)


def test_13_colab_notebook_enforces_runtime_unassign_in_finally() -> None:
    nb = json.loads(NOTEBOOK_PATH.read_text(encoding="utf-8"))
    found_finally_unassign = False
    for cell in nb["cells"]:
        if cell["cell_type"] != "code":
            continue
        tree = ast.parse("".join(cell["source"]))
        for node in ast.walk(tree):
            if isinstance(node, ast.Try) and node.finalbody:
                finally_dump = ast.dump(ast.Module(body=node.finalbody, type_ignores=[]))
                if "unassign" in finally_dump:
                    found_finally_unassign = True
    assert found_finally_unassign, "Notebook must call runtime.unassign() inside a finally: block"


def test_14_colab_notebook_includes_qemu_x86_64_harness() -> None:
    raw = NOTEBOOK_PATH.read_text(encoding="utf-8")
    assert "qemu-system-x86_64" in raw
    assert "nm" in raw


def test_15_required_devpost_deliverables_present() -> None:
    for rel in (
        "LICENSE",
        "Makefile",
        "README.md",
        "CODELAB.md",
        "DEVPOST_SUBMISSION_PACK.md",
        "QNX8_QEMU_Cloud_Verification_Colab.ipynb",
        "include/qnx_detguard.h",
    ):
        p = ROOT_DIR / rel
        assert p.exists() and p.stat().st_size > 100, f"Missing or empty deliverable: {rel}"


def test_16_devpost_submission_pack_honest_provenance_and_deadline() -> None:
    pack_md = (ROOT_DIR / "DEVPOST_SUBMISSION_PACK.md").read_text(encoding="utf-8")
    assert "2026-12-15" in pack_md
    assert "qnx.devpost.com" in pack_md
    assert "is_native_qnx_neutrino_target: false" in pack_md
    assert "No native QNX hardware latency numbers are claimed in host-only runs" in pack_md


def test_17_zero_plaintext_emails_or_secrets_in_repository() -> None:
    for path in ROOT_DIR.rglob("*"):
        if not path.is_file() or "build" in path.parts or ".pytest_cache" in path.parts:
            continue
        if path.suffix in {".o", ".out", ".pyc", ".mp4"}:
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        emails = EMAIL_RE.findall(text)
        assert not emails, f"Plaintext email pattern found in {path.relative_to(ROOT_DIR)}: {emails}"
        for pat in SECRET_PATTERNS:
            assert pat.search(text) is None, f"Secret pattern found in {path.relative_to(ROOT_DIR)}"


def test_18_local_footprint_strictly_under_2mb() -> None:
    total_bytes = sum(
        p.stat().st_size
        for p in ROOT_DIR.rglob("*")
        if p.is_file() and ".pytest_cache" not in p.parts
    )
    assert total_bytes < 2 * 1024 * 1024, f"Directory footprint too large: {total_bytes} bytes"
