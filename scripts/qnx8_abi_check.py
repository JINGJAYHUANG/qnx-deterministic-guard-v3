#!/usr/bin/env python3
"""Authentic QNX OS 8.0 Header-Accurate Syntax, ABI & Runtime Contract Verifier.

Performs four independent checks against the `#if defined(__QNXNTO__)` code paths:
  1. Static legacy-API regression gate: FAILS if removed QNX 7.x APIs appear in
     non-comment C code (`<sys/sched_aps.h>`, `SCHED_APS_CREATE_PARTITION`,
     `<sys/netmgr.h>`, `ND_LOCAL_NODE`, `int rcvid`, or malformed `procmgr_ability`).
  2. Full QNX OS 8.0 header-accurate compile (`-D__QNXNTO__=1 -std=c11 -Wall -Wextra
     -Werror -Wshadow -Wconversion -pedantic`) across ALL 11 C source/test files
     using realistic QNX OS 8.0 headers (`typedef int64_t rcvid_t;`, `SCHED_SPORADIC`,
     `TimerCreate`/`TimerSettime`/`struct _itimer`, `procmgr_ability`, `resmgr_attach`,
     `dispatch_create`, `iofunc_*`, `name_attach`/`name_open`) — deliberately OMITTING
     `<sys/sched_aps.h>` and `<sys/netmgr.h>`.
  3. Live compiled+executed `__QNXNTO__` `procmgr_ability()` varargs ABI test:
     links `src/qdg_sched_sandbox.c` with a varargs inspector and asserts every ability
     entry carries `PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY |
     PROCMGR_AOP_LOCK` OR'd with a nonzero `PROCMGR_AID_*`, ending at `PROCMGR_AID_EOL`.
  4. Live compiled+executed `__QNXNTO__` 64-bit `rcvid_t` IPC ABI test:
     links `src/qdg_ipc.c` + `src/qdg_crc32c.c` with mock QNX kernel calls returning
     `rcvid_t = 0x0000000500001234LL` (>32-bit) and asserts:
       - `MsgReply` receives the exact 64-bit `rcvid_t` untruncated,
       - Server-side CRC mismatch sends `MsgError(0x0000000500001234LL, EBADMSG)` and
         returns `QDG_ERR_CRC_MISMATCH` to `qdg_ipc_send`,
       - `_PULSE_CODE_UNBLOCK` extracts all 64 bits via `sival_ptr` and calls
         `MsgError(0x0000000900005678LL, -1)` (never hardcoded `ETIMEDOUT`).
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True

ROOT_DIR = Path(__file__).resolve().parents[1]

CORE_AND_ENTRY_SRCS = [
    "src/qdg_clock.c",
    "src/qdg_crc32c.c",
    "src/qdg_ring.c",
    "src/qdg_ipc.c",
    "src/qdg_watchdog.c",
    "src/qdg_sched_sandbox.c",
    "src/qdg_resmgr.c",
    "src/qdg_main.c",
    "src/qdg_server.c",
    "src/qdg_client.c",
    "tests/test_qdg_unit.c",
]


def strip_c_comments(source: str) -> str:
    no_block = re.sub(r"/\*.*?\*/", "", source, flags=re.DOTALL)
    return re.sub(r"//.*", "", no_block)


def check_forbidden_legacy_qnx7_apis(root: Path = ROOT_DIR) -> list[str]:
    """Return list of violations if removed QNX 7.x APIs or broken patterns exist."""
    violations: list[str] = []
    forbidden_patterns = [
        (re.compile(r"<\s*sys/sched_aps\.h\s*>"), "removed QNX 7.x header <sys/sched_aps.h>"),
        (re.compile(r"\bSCHED_APS_CREATE_PARTITION\b"), "removed QNX 7.x SchedCtl APS macro"),
        (re.compile(r"\bsched_aps_create_parms\b"), "removed QNX 7.x APS struct"),
        (re.compile(r"<\s*sys/netmgr\.h\s*>"), "retired Qnet header <sys/netmgr.h>"),
        (re.compile(r"\bND_LOCAL_NODE\b"), "retired Qnet macro ND_LOCAL_NODE"),
        (re.compile(r"\bint\s+rcvid\b"), "32-bit `int rcvid` truncates QNX 8.0 64-bit rcvid_t"),
        (re.compile(r"\b_NTO_CHF_FIXED_PRIORITY\b"), "disables QNX microkernel priority inheritance"),
        (
            re.compile(
                r"procmgr_ability\s*\(\s*0\s*,\s*PROCMGR_ADN_(?:NON)?ROOT[^,)]*\s*,\s*PROCMGR_AID_"
            ),
            "malformed procmgr_ability(): flags passed separately instead of OR'd into each PROCMGR_AID_*",
        ),
    ]

    scan_files = list((root / "include").glob("*.h")) + list((root / "src").glob("*.c"))
    for path in sorted(scan_files):
        code = strip_c_comments(path.read_text(encoding="utf-8"))
        for pat, reason in forbidden_patterns:
            if pat.search(code):
                violations.append(f"{path.relative_to(root)}: {reason}")
        # Reject QNX UAF/double-free: name_detach(..., 0U) destroys dpp when dispatch_destroy(dpp) also runs
        if "dispatch_destroy(" in code and re.search(r"\bname_detach\s*\([^,)]+,\s*0U?\s*\)", code):
            violations.append(
                f"{path.relative_to(root)}: name_detach(..., 0) destroys dpp before dispatch_destroy(); "
                "must pass NAME_FLAG_DETACH_SAVEDPP after resmgr_detach()"
            )

    # Verify Makefile QNX SDP 8.0 targets pass -D_QNX_SOURCE=1 under strict -std=c11
    for target in ("qnx-x86_64", "qnx-aarch64"):
        mk = subprocess.run(
            ["make", "-n", target],
            cwd=root,
            capture_output=True,
            text=True,
            check=False,
        )
        if mk.returncode != 0 or "-D_QNX_SOURCE=1" not in mk.stdout:
            violations.append(f"Makefile ({target}): missing -D_QNX_SOURCE=1 in QNXCFLAGS under -std=c11")

    return violations


def write_qnx8_stub_headers(inc_root: Path) -> None:
    """Write faithful QNX OS 8.0 header stubs (NO sched_aps.h, NO netmgr.h)."""
    sys_dir = inc_root / "sys"
    pthread_dir = inc_root / "pthread"
    bits_types_dir = inc_root / "bits" / "types"
    for d in (sys_dir, pthread_dir, bits_types_dir):
        d.mkdir(parents=True, exist_ok=True)

    sched_hdr = """#ifndef _SCHED_H_
#define _SCHED_H_
#ifndef _SCHED_H
#define _SCHED_H 1
#endif
#ifndef _BITS_TYPES_STRUCT_SCHED_PARAM_H
#define _BITS_TYPES_STRUCT_SCHED_PARAM_H 1
#endif
#include <time.h>

#define SCHED_FIFO     1
#define SCHED_RR       2
#define SCHED_OTHER    3
#define SCHED_SPORADIC 4

struct sched_param {
    int             sched_priority;
    int             sched_ss_low_priority;
    struct timespec sched_ss_repl_period;
    struct timespec sched_ss_init_budget;
    int             sched_ss_max_repl;
};

int sched_yield(void);
int sched_get_priority_min(int policy);
int sched_get_priority_max(int policy);
#endif
"""
    (inc_root / "sched.h").write_text(sched_hdr, encoding="utf-8")
    (pthread_dir / "sched.h").write_text(sched_hdr, encoding="utf-8")
    (bits_types_dir / "struct_sched_param.h").write_text(sched_hdr, encoding="utf-8")

    (sys_dir / "neutrino.h").write_text(
        """#ifndef _SYS_NEUTRINO_H
#define _SYS_NEUTRINO_H
#if !defined(_QNX_SOURCE)
#error "QNX SDP 8.0 extensions in <sys/neutrino.h> require _QNX_SOURCE under strict -std=c11"
#endif
#include <stdint.h>
#include <stddef.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>

/* QNX OS 8.0: 64-bit signed rcvid_t */
typedef int64_t rcvid_t;
#define __RCVID_T_SIZE 8

#ifndef EOK
#define EOK 0
#endif

#define _NTO_CHF_UNBLOCK       0x0001U
#define _NTO_CHF_DISCONNECT    0x0002U
#define _NTO_CHF_PRIVATE       0x0040U
#define _NTO_SIDE_CHANNEL      0x40000000U
#define _NTO_TIMEOUT_SEND      0x00000010U
#define _NTO_TIMEOUT_REPLY     0x00000020U
#define _NTO_TIMEOUT_RECEIVE   0x00000004U
#define _PULSE_CODE_UNBLOCK    (-32)
#define _PULSE_CODE_DISCONNECT (-33)

struct _pulse {
    uint16_t     type;
    uint16_t     subtype;
    int8_t       code;
    uint8_t      zero[3];
    union sigval value;
    int32_t      scoid;
};

struct _msg_info {
    uint32_t nd;
    int32_t  pid;
    int32_t  chid;
    int32_t  scoid;
    int32_t  coid;
    int32_t  priority;
    ssize_t  srcmsglen;
};

struct _itimer {
    uint64_t nsec;
    uint64_t interval_nsec;
};

typedef struct iov_s {
    void  *iov_base;
    size_t iov_len;
} iov_t;

#define SETIOV(iov, addr, len) do { (iov)->iov_base = (void *)(addr); (iov)->iov_len = (size_t)(len); } while (0)

int ChannelCreate(unsigned flags);
int ChannelDestroy(int chid);
int ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags);
int ConnectDetach(int coid);
long MsgSend(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes);
int MsgSendPulse(int coid, int priority, int code, int value);
rcvid_t MsgReceive(int chid, void *msg, size_t bytes, struct _msg_info *info);
ssize_t MsgRead(rcvid_t rcvid, void *msg, size_t bytes, size_t offset);
int MsgReply(rcvid_t rcvid, long status, const void *msg, size_t bytes);
int MsgError(rcvid_t rcvid, int error);
int TimerTimeout(clockid_t id, int flags, const struct sigevent *notify, const uint64_t *ntime, uint64_t *otime);
int TimerCreate(clockid_t id, const struct sigevent *event);
int TimerSettime(int id, int flags, const struct _itimer *itime, struct _itimer *oitime);
int TimerDestroy(int id);
#endif
""",
        encoding="utf-8",
    )

    (sys_dir / "siginfo.h").write_text(
        """#ifndef _SYS_SIGINFO_H
#define _SYS_SIGINFO_H
#if !defined(_QNX_SOURCE)
#error "QNX SDP 8.0 SIGEV_* macros in <sys/siginfo.h> require _QNX_SOURCE under strict -std=c11"
#endif
#include <signal.h>

#define SIGEV_UNBLOCK_INIT(e) ((void)(e))
#define SIGEV_PULSE_INIT(e, coid, prio, code, val) do { (void)(e); (void)(coid); (void)(prio); (void)(code); (void)(val); } while (0)
#endif
""",
        encoding="utf-8",
    )

    (sys_dir / "procmgr.h").write_text(
        """#ifndef _SYS_PROCMGR_H
#define _SYS_PROCMGR_H
#if !defined(_QNX_SOURCE)
#error "QNX SDP 8.0 <sys/procmgr.h> requires _QNX_SOURCE under strict -std=c11"
#endif
#include <sys/types.h>

#define PROCMGR_ADN_ROOT      0x00010000U
#define PROCMGR_ADN_NONROOT   0x00020000U
#define PROCMGR_AOP_DENY      0x00100000U
#define PROCMGR_AOP_ALLOW     0x00200000U
#define PROCMGR_AOP_LOCK      0x00800000U

#define PROCMGR_AID_EOL       0x00000000U
#define PROCMGR_AID_FORK      0x00000001U
#define PROCMGR_AID_SPAWN     0x00000002U
#define PROCMGR_AID_MEM_ADD   0x00000003U
#define PROCMGR_AID_MEM_PHYS  0x00000004U
#define PROCMGR_AID_IO        0x00000005U
#define PROCMGR_AID_PATHSPACE 0x00000006U

int procmgr_ability(pid_t pid, unsigned ability, ...);
#endif
""",
        encoding="utf-8",
    )

    (sys_dir / "iomsg.h").write_text(
        """#ifndef _SYS_IOMSG_H
#define _SYS_IOMSG_H
#if !defined(_QNX_SOURCE)
#error "QNX SDP 8.0 <sys/iomsg.h> requires _QNX_SOURCE under strict -std=c11"
#endif
#include <stdint.h>

#define _IO_MAX                0x01FFU
#define _IO_XTYPE_MASK         0x0000FFFFU
#define _IO_XTYPE_NONE         0x00000000U

typedef struct io_read_s {
    struct {
        uint16_t type;
        uint16_t combine_len;
        uint32_t nbytes;
        uint32_t xtype;
    } i;
} io_read_t;

typedef struct io_write_s {
    struct {
        uint16_t type;
        uint16_t combine_len;
        uint32_t nbytes;
        uint32_t xtype;
    } i;
} io_write_t;

#define _IO_READ_GET_NBYTES(msg)     ((msg)->i.nbytes)
#define _IO_WRITE_GET_NBYTES(msg)    ((msg)->i.nbytes)
#define _IO_SET_READ_NBYTES(ctp, n)  do { (ctp)->status = (int)(n); } while (0)
#define _IO_SET_WRITE_NBYTES(ctp, n) do { (ctp)->status = (int)(n); } while (0)
#endif
""",
        encoding="utf-8",
    )

    (sys_dir / "resmgr.h").write_text(
        """#ifndef _SYS_RESMGR_H
#define _SYS_RESMGR_H
#if !defined(_QNX_SOURCE)
#error "QNX SDP 8.0 <sys/resmgr.h> requires _QNX_SOURCE under strict -std=c11"
#endif
#include <stdint.h>
#include <stddef.h>
#include <sys/neutrino.h>
#include <sys/iomsg.h>

#define _FTYPE_ANY             0
#define _RESMGR_CONNECT_NFUNCS 16
#define _RESMGR_IO_NFUNCS      24
#define _RESMGR_NPARTS(n)      (-(int)(n))

typedef struct _dispatch dispatch_t;

typedef struct resmgr_context_s {
    rcvid_t          rcvid;
    struct _msg_info info;
    iov_t            iov[4];
    int              status;
    size_t           offset;
} resmgr_context_t;

typedef struct resmgr_attr_s {
    unsigned flags;
    unsigned nparts_max;
    size_t   msg_max_size;
} resmgr_attr_t;

typedef struct iofunc_attr_s iofunc_attr_t;
typedef struct iofunc_ocb_s  iofunc_ocb_t;

#ifndef RESMGR_OCB_T
#define RESMGR_OCB_T iofunc_ocb_t
#endif

typedef struct resmgr_connect_funcs_s {
    unsigned nfuncs;
} resmgr_connect_funcs_t;

typedef struct resmgr_io_funcs_s {
    unsigned nfuncs;
    int (*read)(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb);
    int (*write)(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb);
} resmgr_io_funcs_t;

int resmgr_attach(dispatch_t *dpp, resmgr_attr_t *attr, const char *path,
                  int file_type, unsigned flags,
                  const resmgr_connect_funcs_t *connect_funcs,
                  const resmgr_io_funcs_t *io_funcs,
                  iofunc_attr_t *handle);
int resmgr_detach(dispatch_t *dpp, int id, unsigned flags);
ssize_t resmgr_msgget(resmgr_context_t *ctp, void *msg, size_t size, size_t offset);
#endif
""",
        encoding="utf-8",
    )

    (sys_dir / "iofunc.h").write_text(
        """#ifndef _SYS_IOFUNC_H
#define _SYS_IOFUNC_H
#if !defined(_QNX_SOURCE)
#error "QNX SDP 8.0 <sys/iofunc.h> requires _QNX_SOURCE under strict -std=c11"
#endif
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/resmgr.h>

#ifndef S_IFNAM
#define S_IFNAM 0x5000U
#endif

struct iofunc_attr_s {
    mode_t   mode;
    uint32_t flags;
};

struct iofunc_ocb_s {
    iofunc_attr_t *attr;
    off_t          offset;
};

void iofunc_func_init(unsigned nconnect, resmgr_connect_funcs_t *connect,
                      unsigned nio, resmgr_io_funcs_t *io);
void iofunc_attr_init(iofunc_attr_t *attr, mode_t mode,
                      iofunc_attr_t *dattr, void *info);
int iofunc_read_verify(resmgr_context_t *ctp, io_read_t *msg,
                       iofunc_ocb_t *ocb, int *nonblock);
int iofunc_write_verify(resmgr_context_t *ctp, io_write_t *msg,
                        iofunc_ocb_t *ocb, int *nonblock);
#endif
""",
        encoding="utf-8",
    )

    (sys_dir / "dispatch.h").write_text(
        """#ifndef _SYS_DISPATCH_H
#define _SYS_DISPATCH_H
#if !defined(_QNX_SOURCE)
#error "QNX SDP 8.0 <sys/dispatch.h> requires _QNX_SOURCE under strict -std=c11"
#endif
#include <stdint.h>
#include <stddef.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#include <sys/iofunc.h>

#define NAME_FLAG_DETACH_SAVEDPP 0x00000001U

typedef struct _dispatch_context dispatch_context_t;
typedef resmgr_context_t message_context_t;

typedef struct name_attach_s {
    dispatch_t *dpp;
    int         chid;
    int         mntid;
} name_attach_t;

dispatch_t *dispatch_create(void);
int dispatch_destroy(dispatch_t *dpp);
dispatch_context_t *dispatch_context_alloc(dispatch_t *dpp);
void dispatch_context_free(dispatch_context_t *ctp);
dispatch_context_t *dispatch_block(dispatch_context_t *ctp);
int dispatch_handler(dispatch_context_t *ctp);

int message_attach(dispatch_t *dpp, void *attr, int low, int high,
                   int (*func)(message_context_t *ctp, int code, unsigned flags, void *handle),
                   void *handle);

name_attach_t *name_attach(dispatch_t *dpp, const char *path, unsigned flags);
int name_detach(name_attach_t *attach, unsigned flags);
int name_open(const char *name, unsigned flags);
int name_close(int fd);
#endif
""",
        encoding="utf-8",
    )


def run_qnx8_abi_verification(root: Path = ROOT_DIR) -> dict:
    compiler = "clang" if shutil.which("clang") else "gcc"
    violations = check_forbidden_legacy_qnx7_apis(root)

    work_dir = Path(f"/tmp/qnx8_abi_verify_{os.getpid()}")
    inc_dir = work_dir / "qnx8_inc"
    write_qnx8_stub_headers(inc_dir)

    # 1. Full syntax + strict -Wconversion -Wshadow -pedantic compile under -D__QNXNTO__=1
    syntax_proc = subprocess.run(
        [
            compiler,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wshadow",
            "-Wconversion",
            "-O2",
            "-pedantic",
            "-fsyntax-only",
            "-D__QNXNTO__=1",
            f"-I{inc_dir}",
            "-Iinclude",
            *CORE_AND_ENTRY_SRCS,
        ],
        cwd=root,
        capture_output=True,
        text=True,
        check=False,
    )

    # 2. Compiled & executed live ABI harness for QNX 8.0 procmgr_ability() & 64-bit rcvid_t
    harness_c = work_dir / "qnx8_abi_harness.c"
    harness_bin = work_dir / "qnx8_abi_harness"
    harness_c.write_text(
        r"""
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "qnx_detguard.h"
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Mock QNX OS 8.0 procmgr_ability() varargs inspector ---- */
static unsigned g_seen_abilities[16];
static int g_seen_count = 0;
static int g_saw_eol = 0;
static int g_procmgr_pid = -1;

int procmgr_ability(pid_t pid, unsigned ability, ...) {
    g_procmgr_pid = (int)pid;
    g_seen_count = 0;
    g_saw_eol = 0;

    va_list ap;
    va_start(ap, ability);
    unsigned cur = ability;
    for (int i = 0; i < 16; ++i) {
        if ((cur & 0xFFFFU) == PROCMGR_AID_EOL) {
            g_saw_eol = 1;
            break;
        }
        g_seen_abilities[g_seen_count++] = cur;
        cur = va_arg(ap, unsigned);
    }
    va_end(ap);
    return 0;
}

/* ---- Mock QNX OS 8.0 kernel IPC & 64-bit rcvid_t inspector ---- */
static const rcvid_t k_msg_rcvid = (rcvid_t)0x0000000500001234LL;
static const rcvid_t k_unblock_rcvid = (rcvid_t)0x0000000900005678LL;

static int g_recv_mode = 0; /* 0=valid msg, 1=bad crc msg, 2=unblock pulse */
static qdg_frame_t g_wire_frame;
static rcvid_t g_last_reply_rcvid = 0;
static rcvid_t g_last_error_rcvid = 0;
static int g_last_error_code = 0;
static int g_timer_create_calls = 0;
static int g_timer_settime_calls = 0;
static int g_timer_destroy_calls = 0;

int ChannelCreate(unsigned flags) {
    (void)flags;
    return 42;
}
int ChannelDestroy(int chid) { (void)chid; return 0; }
int ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags) {
    (void)pid; (void)chid; (void)index; (void)flags;
    return (nd == 0U) ? 7 : -1;
}
int ConnectDetach(int coid) { (void)coid; return 0; }
int MsgSendPulse(int coid, int priority, int code, int value) {
    (void)coid; (void)priority; (void)code; (void)value;
    return 0;
}
int TimerTimeout(clockid_t id, int flags, const struct sigevent *notify,
                 const uint64_t *ntime, uint64_t *otime) {
    (void)id; (void)flags; (void)notify; (void)ntime; (void)otime;
    return 0;
}
int TimerCreate(clockid_t id, const struct sigevent *event) {
    (void)event;
    if (id != CLOCK_THREAD_CPUTIME_ID) {
        return -1;
    }
    g_timer_create_calls += 1;
    return 99;
}
int TimerSettime(int id, int flags, const struct _itimer *itime, struct _itimer *oitime) {
    (void)flags; (void)oitime;
    if (id != 99 || itime == NULL || itime->nsec == 0ULL) {
        return -1;
    }
    g_timer_settime_calls += 1;
    return 0;
}
int TimerDestroy(int id) {
    if (id != 99) {
        return -1;
    }
    g_timer_destroy_calls += 1;
    return 0;
}
long MsgSend(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes) {
    (void)coid; (void)sbytes; (void)rmsg; (void)rbytes;
    const qdg_frame_t *f = (const qdg_frame_t *)smsg;
    /* Simulate server-side verification returning EBADMSG on corrupt CRC */
    if (qdg_frame_verify(f) != QDG_OK) {
        errno = EBADMSG;
        return -1L;
    }
    memcpy(rmsg, f, sizeof(qdg_frame_t));
    return 0L;
}
rcvid_t MsgReceive(int chid, void *msg, size_t bytes, struct _msg_info *info) {
    (void)chid; (void)bytes;
    if (info != NULL) {
        info->priority = 63;
    }
    if (g_recv_mode == 2) {
        struct _pulse p;
        memset(&p, 0, sizeof(p));
        p.code = _PULSE_CODE_UNBLOCK;
        p.value.sival_ptr = (void *)(intptr_t)k_unblock_rcvid;
        memcpy(msg, &p, sizeof(p));
        return (rcvid_t)0;
    }
    memcpy(msg, &g_wire_frame, sizeof(g_wire_frame));
    return k_msg_rcvid;
}
int MsgReply(rcvid_t rcvid, long status, const void *msg, size_t bytes) {
    (void)status; (void)msg; (void)bytes;
    g_last_reply_rcvid = rcvid;
    return 0;
}
int MsgError(rcvid_t rcvid, int error) {
    g_last_error_rcvid = rcvid;
    g_last_error_code = error;
    return 0;
}

int main(void) {
    /* 1. Verify fixed procmgr_ability() varargs encoding */
    qdg_sched_sandbox_t sb;
    if (qdg_sched_init(&sb, 1000ULL) != QDG_OK) {
        fprintf(stderr, "qdg_sched_init failed\n");
        return 1;
    }
    if (qdg_sandbox_lock_least_privilege(&sb) != QDG_OK) {
        fprintf(stderr, "qdg_sandbox_lock_least_privilege failed\n");
        return 2;
    }
    const unsigned req_flags =
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK;
    if (g_procmgr_pid != 0 || !g_saw_eol || g_seen_count < 6) {
        fprintf(stderr, "procmgr_ability malformed: pid=%d eol=%d count=%d\n",
                g_procmgr_pid, g_saw_eol, g_seen_count);
        return 3;
    }
    unsigned found_mask = 0U;
    for (int i = 0; i < g_seen_count; ++i) {
        if ((g_seen_abilities[i] & req_flags) != req_flags) {
            fprintf(stderr, "ability[%d]=0x%08x missing required ADN_ROOT|ADN_NONROOT|AOP_DENY|AOP_LOCK\n",
                    i, g_seen_abilities[i]);
            return 4;
        }
        unsigned aid = g_seen_abilities[i] & 0xFFFFU;
        if (aid == PROCMGR_AID_EOL) {
            fprintf(stderr, "ability[%d] has zero AID (premature EOL!)\n", i);
            return 5;
        }
        found_mask |= (1U << aid);
    }
    unsigned want_mask = (1U << PROCMGR_AID_FORK) | (1U << PROCMGR_AID_SPAWN) |
                         (1U << PROCMGR_AID_MEM_ADD) | (1U << PROCMGR_AID_MEM_PHYS) |
                         (1U << PROCMGR_AID_IO) | (1U << PROCMGR_AID_PATHSPACE);
    if ((found_mask & want_mask) != want_mask) {
        fprintf(stderr, "missing required PROCMGR_AID bits: got 0x%x want 0x%x\n",
                found_mask, want_mask);
        return 6;
    }

    /* 2. Verify QNX OS 8.0 TimerCreate(CLOCK_THREAD_CPUTIME_ID) + TimerSettime + TimerDestroy */
    qdg_ipc_channel_t ch;
    if (qdg_ipc_channel_init(&ch) != QDG_OK) {
        fprintf(stderr, "qdg_ipc_channel_init failed\n");
        return 7;
    }
    qdg_cpu_watchdog_t cw;
    if (qdg_cpu_watchdog_arm(&cw, &ch, 0, 63U, 8000000ULL) != QDG_OK) {
        fprintf(stderr, "qdg_cpu_watchdog_arm failed\n");
        return 8;
    }
    qdg_cpu_watchdog_disarm(&cw);
    if (g_timer_create_calls != 1 || g_timer_settime_calls != 1 || g_timer_destroy_calls != 1) {
        fprintf(stderr, "TimerCreate/Settime/Destroy counts wrong\n");
        return 9;
    }

    /* 3. Verify 64-bit rcvid_t preserved end-to-end across MsgReceive & MsgReply */
    qdg_recv_kind_t kind = QDG_RECV_NONE;
    qdg_rcvid_t rcvid;
    qdg_frame_t out_msg;
    qdg_pulse_t out_pulse;
    (void)qdg_frame_pack(&g_wire_frame, (uint8_t)QDG_MSG_ACTUATOR_CMD, 63U, 1U, 1ULL, 100ULL, NULL, 0U);
    g_recv_mode = 0;
    if (qdg_ipc_receive(&ch, &kind, &rcvid, &out_msg, &out_pulse, 0ULL) != QDG_OK ||
        rcvid.id != k_msg_rcvid) {
        fprintf(stderr, "64-bit rcvid_t truncated in MsgReceive\n");
        return 10;
    }
    if (qdg_ipc_reply(&ch, rcvid, &g_wire_frame) != QDG_OK || g_last_reply_rcvid != k_msg_rcvid) {
        fprintf(stderr, "64-bit rcvid_t truncated in MsgReply\n");
        return 11;
    }

    /* 4. Verify server-side CRC rejection sends MsgError(64-bit rcvid, EBADMSG) */
    g_wire_frame.payload[0] ^= 0xAAU;
    g_recv_mode = 1;
    if (qdg_ipc_receive(&ch, &kind, &rcvid, &out_msg, &out_pulse, 0ULL) != QDG_ERR_CRC_MISMATCH ||
        g_last_error_rcvid != k_msg_rcvid || g_last_error_code != EBADMSG) {
        fprintf(stderr, "server-side CRC rejection failed on QNX path\n");
        return 12;
    }
    qdg_frame_t rep_dummy;
    if (qdg_ipc_send(&ch, &g_wire_frame, &rep_dummy, 0ULL) != QDG_ERR_CRC_MISMATCH) {
        fprintf(stderr, "qdg_ipc_send did not propagate server EBADMSG\n");
        return 13;
    }

    /* 5. Verify _PULSE_CODE_UNBLOCK calls MsgError(64-bit unblock_rcvid, -1) */
    g_recv_mode = 2;
    if (qdg_ipc_receive(&ch, &kind, &rcvid, &out_msg, &out_pulse, 0ULL) != QDG_OK ||
        kind != QDG_RECV_PULSE ||
        out_pulse.code != QDG_PULSE_CLIENT_UNBLOCK ||
        out_pulse.rcvid_value != k_unblock_rcvid ||
        g_last_error_rcvid != k_unblock_rcvid ||
        g_last_error_code != -1) {
        fprintf(stderr, "_PULSE_CODE_UNBLOCK failed 64-bit rcvid or MsgError(-1) check\n");
        return 14;
    }

    qdg_ipc_channel_destroy(&ch);
    printf("QNX8_ABI_HARNESS_OK\n");
    return 0;
}
""",
        encoding="utf-8",
    )

    build_harness = subprocess.run(
        [
            compiler,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wshadow",
            "-Wconversion",
            "-O2",
            "-pedantic",
            "-D__QNXNTO__=1",
            f"-I{inc_dir}",
            "-Iinclude",
            "src/qdg_clock.c",
            "src/qdg_crc32c.c",
            "src/qdg_ipc.c",
            "src/qdg_sched_sandbox.c",
            str(harness_c),
            "-pthread",
            "-o",
            str(harness_bin),
        ],
        cwd=root,
        capture_output=True,
        text=True,
        check=False,
    )

    harness_run_ok = False
    harness_stdout = ""
    harness_stderr = build_harness.stderr
    if build_harness.returncode == 0:
        run_proc = subprocess.run(
            [str(harness_bin)],
            cwd=root,
            capture_output=True,
            text=True,
            check=False,
        )
        harness_run_ok = (run_proc.returncode == 0 and "QNX8_ABI_HARNESS_OK" in run_proc.stdout)
        harness_stdout = run_proc.stdout.strip()
        if run_proc.stderr:
            harness_stderr = run_proc.stderr

    all_ok = (
        len(violations) == 0
        and syntax_proc.returncode == 0
        and syntax_proc.stderr.strip() == ""
        and build_harness.returncode == 0
        and harness_run_ok
    )

    return {
        "all_passed": all_ok,
        "legacy_api_violations": violations,
        "qnx8_syntax_rc": syntax_proc.returncode,
        "qnx8_syntax_stderr": syntax_proc.stderr.strip(),
        "abi_harness_build_rc": build_harness.returncode,
        "abi_harness_passed": harness_run_ok,
        "abi_harness_stdout": harness_stdout,
        "abi_harness_stderr": harness_stderr.strip(),
    }


if __name__ == "__main__":
    result = run_qnx8_abi_verification(ROOT_DIR)
    print(json.dumps(result, indent=2))
    sys.exit(0 if result["all_passed"] else 1)
