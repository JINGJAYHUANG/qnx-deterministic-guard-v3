#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE 1
#endif
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * qdg_resmgr.c — QNX OS 8.0 /dev/detguard Resource Manager & True 2-Process
 * Client/Server IPC Isolation (name_attach / name_open on QNX OS 8.0;
 * zero-heap 127.0.0.1 loopback stream IPC on POSIX CI hosts).
 *
 * Zero dynamic heap allocation (0 malloc/calloc/realloc/free).
 */

#include "qnx_detguard.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#if defined(__QNXNTO__)
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

/* =========================================================================
 * Shared Zero-Heap State & Deterministic Telemetry Formatting
 * ========================================================================= */

qdg_status_t qdg_resmgr_state_init(qdg_resmgr_state_t *st, bool lock_sandbox) {
    if (st == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(st, 0, sizeof(*st));
    uint64_t now = qdg_clock_now_ns();

    qdg_ring_init(&st->ring);
    qdg_watchdog_init(&st->watchdog, 3U, &st->ring, now);
    if (qdg_watchdog_register_task(&st->watchdog,
                                   101U,
                                   "brake_actuator_ctrl",
                                   63U,
                                   50000000ULL, /* 50 ms deadline */
                                   3U,
                                   now) != QDG_OK) {
        return QDG_ERR_SYS;
    }

    if (qdg_ipc_channel_init(&st->pulse_ch) != QDG_OK) {
        return QDG_ERR_SYS;
    }

    if (qdg_sched_init(&st->sandbox, now) != QDG_OK) {
        qdg_ipc_channel_destroy(&st->pulse_ch);
        return QDG_ERR_SYS;
    }
    /* Reserve 50% for Safety_AEB (50ms/100ms) + 25% for Cockpit_HMI (25ms/100ms) => 25% System */
    if (qdg_sporadic_register(&st->sandbox, "Safety_AEB", 63, 20,
                              100000000ULL, 50000000ULL, 1, now, &st->aeb_task_id) != QDG_OK ||
        qdg_sporadic_register(&st->sandbox, "Cockpit_HMI", 30, 10,
                              100000000ULL, 25000000ULL, 1, now, &st->hmi_task_id) != QDG_OK) {
        qdg_ipc_channel_destroy(&st->pulse_ch);
        return QDG_ERR_SYS;
    }

    if (qdg_cpu_watchdog_arm(&st->cpu_wd, &st->pulse_ch, st->aeb_task_id, 63U, 8000000ULL) != QDG_OK) {
        qdg_ipc_channel_destroy(&st->pulse_ch);
        return QDG_ERR_SYS;
    }

    if (lock_sandbox) {
        if (qdg_sandbox_lock_least_privilege(&st->sandbox) != QDG_OK) {
            qdg_cpu_watchdog_disarm(&st->cpu_wd);
            qdg_ipc_channel_destroy(&st->pulse_ch);
            return QDG_ERR_SYS;
        }
    }

    st->running = true;
    return QDG_OK;
}

void qdg_resmgr_state_destroy(qdg_resmgr_state_t *st) {
    if (st == NULL) {
        return;
    }
    qdg_cpu_watchdog_disarm(&st->cpu_wd);
    qdg_ipc_channel_destroy(&st->pulse_ch);
    st->running = false;
}

size_t qdg_resmgr_format_telemetry_json(const qdg_resmgr_state_t *st,
                                        char *out_buf,
                                        size_t out_cap) {
    if (st == NULL || out_buf == NULL || out_cap == 0U) {
        return 0U;
    }
    const qdg_sporadic_task_t *aeb = &st->sandbox.tasks[st->aeb_task_id];
    int n = snprintf(
        out_buf,
        out_cap,
        "{"
        "\"engine\":\"%s\","
        "\"version\":\"%s\","
        "\"device\":\"%s\","
        "\"backend\":\"%s\","
        "\"safety_state\":\"%s\","
        "\"frames_ok\":%" PRIu64 ","
        "\"crc_rejected\":%" PRIu64 ","
        "\"ring_depth\":%zu,"
        "\"sporadic_aeb_prio\":%d,"
        "\"sporadic_throttles\":%" PRIu64 ","
        "\"cpu_overruns\":%" PRIu64 ","
        "\"system_reserve_pct\":%u,"
        "\"sandbox_locked\":%s,"
        "\"sandbox_enforcement_mode\":\"%s\","
        "\"fork_denials_eperm\":%" PRIu64 ","
        "\"requests_served\":%" PRIu64
        "}\n",
        QDG_ENGINE_NAME,
        QDG_VERSION_STR,
        QDG_RESMGR_PATH,
        qdg_backend_name(),
        qdg_safety_state_str(st->watchdog.state),
        st->frames_ok,
        st->frames_crc_rejected,
        qdg_ring_count(&st->ring),
        aeb->current_priority,
        st->sandbox.total_throttles,
        st->cpu_wd.overruns_detected,
        (unsigned)st->sandbox.system_reserve_pct,
        st->sandbox.abilities_locked ? "true" : "false",
        qdg_sandbox_enforcement_mode(),
        st->sandbox.fork_denials_verified,
        st->requests_served
    );
    if (n < 0) {
        out_buf[0] = '\0';
        return 0U;
    }
    size_t len = (size_t)n;
    if (len >= out_cap) {
        len = out_cap - 1U;
    }
    return len;
}

void qdg_resmgr_handle_request(qdg_resmgr_state_t *st,
                               const qdg_proc_req_t *req,
                               qdg_proc_rep_t *rep) {
    if (st == NULL || req == NULL || rep == NULL) {
        return;
    }
    memset(rep, 0, sizeof(*rep));
    if (req->magic != QDG_FRAME_MAGIC) {
        rep->status = (int32_t)QDG_ERR_BAD_FRAME;
        rep->sys_errno = EBADMSG;
        rep->safety_state = (uint32_t)st->watchdog.state;
        return;
    }

    st->requests_served += 1ULL;
    uint64_t now = qdg_clock_now_ns() + st->virtual_clock_offset_ns;

    switch ((qdg_proc_cmd_t)req->cmd) {
        case QDG_CMD_FRAME: {
            qdg_status_t vst = qdg_frame_verify(&req->frame);
            if (vst != QDG_OK) {
                st->frames_crc_rejected += 1ULL;
                (void)qdg_watchdog_ingest_frame(&st->watchdog, &req->frame, now);
                rep->status = (int32_t)vst;
                rep->sys_errno = EBADMSG;
            } else {
                qdg_status_t ist = qdg_watchdog_ingest_frame(&st->watchdog, &req->frame, now);
                if (ist == QDG_OK) {
                    st->frames_ok += 1ULL;
                    rep->status = (int32_t)QDG_OK;
                    rep->sys_errno = 0;
                } else {
                    rep->status = (int32_t)ist;
                    rep->sys_errno = EBADMSG;
                }
            }
            break;
        }
        case QDG_CMD_TELEMETRY: {
            rep->status = (int32_t)QDG_OK;
            rep->sys_errno = 0;
            break;
        }
        case QDG_CMD_INJECT_DEADLINE_MISS: {
            uint64_t adv = (req->arg_u64 > 0ULL) ? req->arg_u64 : 200000000ULL;
            st->virtual_clock_offset_ns += adv;
            now = qdg_clock_now_ns() + st->virtual_clock_offset_ns;
            (void)qdg_watchdog_poll(&st->watchdog, now);
            rep->status = (st->watchdog.state == QDG_STATE_SAFE_HALT)
                ? (int32_t)QDG_ERR_TIMEOUT
                : (int32_t)QDG_OK;
            rep->sys_errno = (st->watchdog.state == QDG_STATE_SAFE_HALT) ? ETIMEDOUT : 0;
            break;
        }
        case QDG_CMD_INJECT_BUDGET_OVERRUN: {
            uint64_t exec_ns = (req->arg_u64 > 0ULL) ? req->arg_u64 : 60000000ULL;
            bool throttled = false;
            (void)qdg_sporadic_account_slice(&st->sandbox, st->aeb_task_id, exec_ns, now, &throttled);
            bool cpu_tripped = false;
            (void)qdg_cpu_watchdog_check(&st->cpu_wd, &st->pulse_ch, exec_ns, &cpu_tripped);
            if (throttled || cpu_tripped) {
                qdg_watchdog_record_cpu_overrun(&st->watchdog, 101U, now);
            }
            rep->status = (throttled || cpu_tripped)
                ? (int32_t)QDG_ERR_OVERRUN
                : (int32_t)QDG_OK;
            rep->sys_errno = 0;
            break;
        }
        case QDG_CMD_PROBE_SANDBOX_FORK: {
            int ferr = 0;
            qdg_status_t fst = qdg_sandbox_guarded_fork(&st->sandbox, &ferr);
            rep->status = (int32_t)fst;
            rep->sys_errno = ferr;
            break;
        }
        case QDG_CMD_SHUTDOWN: {
            st->running = false;
            rep->status = (int32_t)QDG_OK;
            rep->sys_errno = 0;
            break;
        }
        default: {
            rep->status = (int32_t)QDG_ERR_INVALID_ARG;
            rep->sys_errno = EINVAL;
            break;
        }
    }

    rep->safety_state = (uint32_t)st->watchdog.state;
    rep->text_len = (uint32_t)qdg_resmgr_format_telemetry_json(st, rep->text, sizeof(rep->text));
}

#if defined(__QNXNTO__)

/* =========================================================================
 * Native QNX OS 8.0 /dev/detguard Resource Manager + name_attach/name_open
 * ========================================================================= */

#define QDG_QNX_PROC_MSG_TYPE ((uint16_t)(_IO_MAX + 1U))

typedef struct qdg_qnx_wire_req {
    uint16_t       type;
    uint16_t       subtype;
    uint32_t       reserved;
    qdg_proc_req_t body;
} qdg_qnx_wire_req_t;

static qdg_resmgr_state_t *g_qnx_resmgr_state = NULL;

static int qdg_qnx_io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_read_verify(ctp, msg, ocb, &nonblock);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    if (g_qnx_resmgr_state == NULL) {
        return EIO;
    }

    if (ocb->offset == 0 || g_qnx_resmgr_state->telemetry_len == 0U) {
        g_qnx_resmgr_state->telemetry_len = qdg_resmgr_format_telemetry_json(
            g_qnx_resmgr_state,
            g_qnx_resmgr_state->telemetry_buf,
            sizeof(g_qnx_resmgr_state->telemetry_buf)
        );
    }
    size_t snap_len = g_qnx_resmgr_state->telemetry_len;
    if (ocb->offset < 0 || (size_t)ocb->offset >= snap_len) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    size_t avail = snap_len - (size_t)ocb->offset;
    size_t nbytes = (size_t)_IO_READ_GET_NBYTES(msg);
    if (nbytes > avail) {
        nbytes = avail;
    }
    SETIOV(&ctp->iov[0], g_qnx_resmgr_state->telemetry_buf + ocb->offset, nbytes);
    _IO_SET_READ_NBYTES(ctp, nbytes);
    ocb->offset += (off_t)nbytes;
    return _RESMGR_NPARTS(1);
}

static int qdg_qnx_io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_write_verify(ctp, msg, ocb, &nonblock);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    if (g_qnx_resmgr_state == NULL) {
        return EIO;
    }

    size_t nbytes = (size_t)_IO_WRITE_GET_NBYTES(msg);
    if (nbytes == sizeof(qdg_frame_t)) {
        qdg_frame_t frame;
        if (resmgr_msgget(ctp, &frame, sizeof(frame), sizeof(msg->i)) < 0) {
            return EBADMSG;
        }
        qdg_proc_req_t preq;
        qdg_proc_rep_t prep;
        memset(&preq, 0, sizeof(preq));
        preq.magic = QDG_FRAME_MAGIC;
        preq.cmd = (uint32_t)QDG_CMD_FRAME;
        preq.frame = frame;
        qdg_resmgr_handle_request(g_qnx_resmgr_state, &preq, &prep);
        if (prep.sys_errno != 0) {
            return prep.sys_errno;
        }
        _IO_SET_WRITE_NBYTES(ctp, nbytes);
        return _RESMGR_NPARTS(0);
    }

    if (nbytes > 0U && nbytes < 64U) {
        char cmd_buf[64];
        memset(cmd_buf, 0, sizeof(cmd_buf));
        if (resmgr_msgget(ctp, cmd_buf, nbytes, sizeof(msg->i)) < 0) {
            return EBADMSG;
        }
        qdg_proc_req_t preq;
        qdg_proc_rep_t prep;
        memset(&preq, 0, sizeof(preq));
        preq.magic = QDG_FRAME_MAGIC;
        if (strncmp(cmd_buf, "FAULT_DEADLINE", 14U) == 0) {
            preq.cmd = (uint32_t)QDG_CMD_INJECT_DEADLINE_MISS;
        } else if (strncmp(cmd_buf, "FAULT_OVERRUN", 13U) == 0) {
            preq.cmd = (uint32_t)QDG_CMD_INJECT_BUDGET_OVERRUN;
        } else if (strncmp(cmd_buf, "PROBE_FORK", 10U) == 0) {
            preq.cmd = (uint32_t)QDG_CMD_PROBE_SANDBOX_FORK;
        } else if (strncmp(cmd_buf, "SHUTDOWN", 8U) == 0) {
            preq.cmd = (uint32_t)QDG_CMD_SHUTDOWN;
        } else {
            return EINVAL;
        }
        qdg_resmgr_handle_request(g_qnx_resmgr_state, &preq, &prep);
        _IO_SET_WRITE_NBYTES(ctp, nbytes);
        return _RESMGR_NPARTS(0);
    }
    return EBADMSG;
}

static int qdg_qnx_msg_cb(message_context_t *ctp, int code, unsigned flags, void *handle) {
    (void)code;
    (void)flags;
    qdg_resmgr_state_t *st = (qdg_resmgr_state_t *)handle;
    if (st == NULL || ctp == NULL) {
        return EINVAL;
    }
    qdg_qnx_wire_req_t wreq;
    memset(&wreq, 0, sizeof(wreq));
    if (MsgRead(ctp->rcvid, &wreq, sizeof(wreq), 0U) < (ssize_t)sizeof(wreq)) {
        (void)MsgError(ctp->rcvid, EBADMSG);
        return 0;
    }
    qdg_proc_rep_t rep;
    qdg_resmgr_handle_request(st, &wreq.body, &rep);
    if (rep.status == (int32_t)QDG_ERR_CRC_MISMATCH && wreq.body.cmd == (uint32_t)QDG_CMD_FRAME) {
        (void)MsgError(ctp->rcvid, EBADMSG);
        return 0;
    }
    (void)MsgReply(ctp->rcvid, EOK, &rep, sizeof(rep));
    return 0;
}

qdg_status_t qdg_resmgr_serve(qdg_resmgr_state_t *st,
                              uint16_t host_port,
                              uint32_t max_requests,
                              uint16_t *out_bound_port,
                              int ready_notify_fd) {
    (void)host_port;
    if (st == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    if (out_bound_port != NULL) {
        *out_bound_port = 0U;
    }

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        return QDG_ERR_SYS;
    }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 2U;
    rattr.msg_max_size = 2048U;

    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_attr_t attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = qdg_qnx_io_read;
    io_funcs.write = qdg_qnx_io_write;
    iofunc_attr_init(&attr, (mode_t)(S_IFNAM | 0666U), NULL, NULL);

    g_qnx_resmgr_state = st;
    int res_id = resmgr_attach(dpp, &rattr, QDG_RESMGR_PATH, _FTYPE_ANY, 0U,
                               &connect_funcs, &io_funcs, &attr);
    if (res_id == -1) {
        (void)dispatch_destroy(dpp);
        return QDG_ERR_SYS;
    }

    name_attach_t *named = name_attach(dpp, QDG_QNX_SERVICE_NAME, 0U);
    if (named == NULL) {
        (void)resmgr_detach(dpp, res_id, 0U);
        (void)dispatch_destroy(dpp);
        return QDG_ERR_SYS;
    }

    if (message_attach(dpp, NULL, (int)QDG_QNX_PROC_MSG_TYPE, (int)QDG_QNX_PROC_MSG_TYPE,
                       qdg_qnx_msg_cb, st) == -1) {
        (void)resmgr_detach(dpp, res_id, 0U);
        (void)name_detach(named, NAME_FLAG_DETACH_SAVEDPP);
        (void)dispatch_destroy(dpp);
        g_qnx_resmgr_state = NULL;
        return QDG_ERR_SYS;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        (void)resmgr_detach(dpp, res_id, 0U);
        (void)name_detach(named, NAME_FLAG_DETACH_SAVEDPP);
        (void)dispatch_destroy(dpp);
        g_qnx_resmgr_state = NULL;
        return QDG_ERR_SYS;
    }

    /* Lock process abilities AFTER resmgr_attach/name_attach bind pathname space */
    if (!st->sandbox.abilities_locked) {
        (void)qdg_sandbox_lock_least_privilege(&st->sandbox);
    }

    if (ready_notify_fd >= 0) {
        uint16_t ready_val = 1U;
        (void)write(ready_notify_fd, &ready_val, sizeof(ready_val));
    }

    while (st->running) {
        if (max_requests > 0U && st->requests_served >= (uint64_t)max_requests) {
            break;
        }
        ctp = dispatch_block(ctp);
        if (ctp == NULL) {
            break;
        }
        (void)dispatch_handler(ctp);
    }

    dispatch_context_free(ctp);
    /* Detach /dev/detguard BEFORE name_detach(..., NAME_FLAG_DETACH_SAVEDPP), then destroy dpp */
    (void)resmgr_detach(dpp, res_id, 0U);
    (void)name_detach(named, NAME_FLAG_DETACH_SAVEDPP);
    (void)dispatch_destroy(dpp);
    g_qnx_resmgr_state = NULL;
    return QDG_OK;
}

qdg_status_t qdg_proc_client_connect(qdg_proc_client_t *cli, uint16_t host_port) {
    (void)host_port;
    if (cli == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(cli, 0, sizeof(*cli));
    cli->coid = name_open(QDG_QNX_SERVICE_NAME, 0U);
    if (cli->coid < 0) {
        return QDG_ERR_SYS;
    }
    cli->connected = true;
    return QDG_OK;
}

qdg_status_t qdg_proc_client_call(qdg_proc_client_t *cli,
                                  const qdg_proc_req_t *req,
                                  qdg_proc_rep_t *rep) {
    if (cli == NULL || !cli->connected || req == NULL || rep == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    qdg_qnx_wire_req_t wreq;
    memset(&wreq, 0, sizeof(wreq));
    wreq.type = QDG_QNX_PROC_MSG_TYPE;
    wreq.body = *req;
    memset(rep, 0, sizeof(*rep));
    long rc = MsgSend(cli->coid, &wreq, sizeof(wreq), rep, sizeof(*rep));
    if (rc < 0) {
        if (errno == EBADMSG) {
            rep->status = (int32_t)QDG_ERR_CRC_MISMATCH;
            rep->sys_errno = EBADMSG;
            return QDG_ERR_CRC_MISMATCH;
        }
        return QDG_ERR_SYS;
    }
    return (qdg_status_t)rep->status;
}

void qdg_proc_client_close(qdg_proc_client_t *cli) {
    if (cli == NULL || !cli->connected) {
        return;
    }
    (void)name_close(cli->coid);
    cli->coid = -1;
    cli->connected = false;
}

#else

/* =========================================================================
 * Portable POSIX Host 2-Process Loopback Resource Manager Twin (0 heap)
 *   - Uses 127.0.0.1 AF_INET/SOCK_STREAM so zero temp socket files exist on
 *     disk and zero unlink() cleanup calls are needed.
 * ========================================================================= */

static int qdg_send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0U;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int qdg_recv_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0U;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

qdg_status_t qdg_resmgr_serve(qdg_resmgr_state_t *st,
                              uint16_t host_port,
                              uint32_t max_requests,
                              uint16_t *out_bound_port,
                              int ready_notify_fd) {
    if (st == NULL) {
        return QDG_ERR_INVALID_ARG;
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return QDG_ERR_SYS;
    }

    int opt = 1;
    (void)setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, (socklen_t)sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(host_port);

    if (bind(listen_fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) < 0) {
        (void)close(listen_fd);
        return QDG_ERR_SYS;
    }
    if (listen(listen_fd, 8) < 0) {
        (void)close(listen_fd);
        return QDG_ERR_SYS;
    }

    struct sockaddr_in actual;
    socklen_t actual_len = (socklen_t)sizeof(actual);
    memset(&actual, 0, sizeof(actual));
    uint16_t bound_port = host_port;
    if (getsockname(listen_fd, (struct sockaddr *)&actual, &actual_len) == 0) {
        bound_port = ntohs(actual.sin_port);
    }
    if (out_bound_port != NULL) {
        *out_bound_port = bound_port;
    }

    /* Lock least-privilege sandbox AFTER binding server endpoint */
    (void)qdg_sandbox_lock_least_privilege(&st->sandbox);

    if (ready_notify_fd >= 0) {
        (void)write(ready_notify_fd, &bound_port, sizeof(bound_port));
    }

    while (st->running) {
        if (max_requests > 0U && st->requests_served >= (uint64_t)max_requests) {
            break;
        }
        int conn_fd = accept(listen_fd, NULL, NULL);
        if (conn_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        int nodelay = 1;
        (void)setsockopt(conn_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, (socklen_t)sizeof(nodelay));

        while (st->running) {
            if (max_requests > 0U && st->requests_served >= (uint64_t)max_requests) {
                break;
            }
            qdg_proc_req_t req;
            qdg_proc_rep_t rep;
            if (qdg_recv_all(conn_fd, &req, sizeof(req)) != 0) {
                break;
            }
            qdg_resmgr_handle_request(st, &req, &rep);
            if (qdg_send_all(conn_fd, &rep, sizeof(rep)) != 0) {
                break;
            }
        }
        (void)close(conn_fd);
    }

    (void)close(listen_fd);
    return QDG_OK;
}

qdg_status_t qdg_proc_client_connect(qdg_proc_client_t *cli, uint16_t host_port) {
    if (cli == NULL || host_port == 0U) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(cli, 0, sizeof(*cli));
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return QDG_ERR_SYS;
    }
    int nodelay = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, (socklen_t)sizeof(nodelay));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(host_port);

    if (connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) < 0) {
        (void)close(fd);
        return QDG_ERR_SYS;
    }
    cli->sock_fd = fd;
    cli->connected = true;
    return QDG_OK;
}

qdg_status_t qdg_proc_client_call(qdg_proc_client_t *cli,
                                  const qdg_proc_req_t *req,
                                  qdg_proc_rep_t *rep) {
    if (cli == NULL || !cli->connected || req == NULL || rep == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    if (qdg_send_all(cli->sock_fd, req, sizeof(*req)) != 0) {
        return QDG_ERR_SYS;
    }
    if (qdg_recv_all(cli->sock_fd, rep, sizeof(*rep)) != 0) {
        return QDG_ERR_SYS;
    }
    return (qdg_status_t)rep->status;
}

void qdg_proc_client_close(qdg_proc_client_t *cli) {
    if (cli == NULL || !cli->connected) {
        return;
    }
    (void)close(cli->sock_fd);
    cli->sock_fd = -1;
    cli->connected = false;
}

#endif /* __QNXNTO__ */
