#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE 1
#endif
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "qnx_detguard.h"
#include <errno.h>
#include <string.h>
#include <time.h>

#if defined(__QNXNTO__)

/* =========================================================================
 * Native QNX OS 8.0 (Neutrino) Microkernel IPC Backend
 *   - ChannelCreate(_NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT | _NTO_CHF_PRIVATE)
 *     deliberately omits _NTO_CHF_FIXED_PRIORITY so dynamic priority
 *     inheritance boosts the server thread to max(client priority).
 *   - Uses 64-bit rcvid_t everywhere (QNX OS 8.0 promotion from 32-bit int).
 *   - Uses ConnectAttach(0U, ...) directly without retired <sys/netmgr.h> /
 *     ND_LOCAL_NODE (Qnet removed in QNX OS 8.0).
 *   - Handles _PULSE_CODE_UNBLOCK via MsgError(unblock_rcvid, -1) to preserve
 *     the kernel's original unblock status (ETIMEDOUT, EINTR, etc.).
 *   - Verifies CRC-32C server-side (MsgError(rcvid, EBADMSG)) so QNX and
 *     POSIX paths exercise identical wire-fault rejection semantics.
 * ========================================================================= */

typedef union qdg_qnx_recv_buf {
    struct _pulse pulse;
    qdg_frame_t   frame;
} qdg_qnx_recv_buf_t;

qdg_status_t qdg_ipc_channel_init(qdg_ipc_channel_t *ch) {
    if (ch == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(ch, 0, sizeof(*ch));
    const unsigned flags = _NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT | _NTO_CHF_PRIVATE;
    ch->chid = ChannelCreate(flags);
    if (ch->chid < 0) {
        return QDG_ERR_SYS;
    }
    /* Local node is 0U in QNX OS 8.0 (Qnet / <sys/netmgr.h> removed). */
    ch->coid_self = ConnectAttach(0U, 0, ch->chid, _NTO_SIDE_CHANNEL, 0);
    if (ch->coid_self < 0) {
        (void)ChannelDestroy(ch->chid);
        ch->chid = -1;
        return QDG_ERR_SYS;
    }
    atomic_init(&ch->msg_handled_ok, 0ULL);
    atomic_init(&ch->msg_crc_rejected, 0ULL);
    atomic_init(&ch->pulses_delivered, 0ULL);
    atomic_init(&ch->client_unblocks, 0ULL);
    ch->initialized = true;
    ch->closed = false;
    return QDG_OK;
}

void qdg_ipc_channel_close(qdg_ipc_channel_t *ch) {
    if (ch == NULL || !ch->initialized || ch->closed) {
        return;
    }
    ch->closed = true;
    (void)MsgSendPulse(ch->coid_self, 63, QDG_PULSE_SHUTDOWN, 0);
}

void qdg_ipc_channel_destroy(qdg_ipc_channel_t *ch) {
    if (ch == NULL || !ch->initialized) {
        return;
    }
    qdg_ipc_channel_close(ch);
    if (ch->coid_self >= 0) {
        (void)ConnectDetach(ch->coid_self);
        ch->coid_self = -1;
    }
    if (ch->chid >= 0) {
        (void)ChannelDestroy(ch->chid);
        ch->chid = -1;
    }
    ch->initialized = false;
}

qdg_status_t qdg_ipc_send(qdg_ipc_channel_t *ch,
                          const qdg_frame_t *req,
                          qdg_frame_t *out_rep,
                          uint64_t timeout_ns) {
    if (ch == NULL || req == NULL || out_rep == NULL || !ch->initialized) {
        return QDG_ERR_INVALID_ARG;
    }
    if (ch->closed) {
        return QDG_ERR_CLOSED;
    }

    /*
     * Transmit frame verbatim over MsgSend so the SERVER enforces CRC-32C
     * authentication and responds with MsgError(rcvid, EBADMSG) on corruption.
     */
    if (timeout_ns > 0ULL) {
        struct sigevent ev;
        SIGEV_UNBLOCK_INIT(&ev);
        uint64_t nsec = timeout_ns;
        if (TimerTimeout(CLOCK_MONOTONIC,
                         _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                         &ev, &nsec, NULL) < 0) {
            return QDG_ERR_SYS;
        }
    }

    long rc = MsgSend(ch->coid_self, req, sizeof(*req), out_rep, sizeof(*out_rep));
    if (rc < 0) {
        if (errno == ETIMEDOUT) {
            return QDG_ERR_TIMEOUT;
        }
        if (errno == EBADMSG) {
            return QDG_ERR_CRC_MISMATCH;
        }
        return QDG_ERR_SYS;
    }
    return qdg_frame_verify(out_rep);
}

qdg_status_t qdg_ipc_send_pulse(qdg_ipc_channel_t *ch,
                                uint8_t priority,
                                int8_t code,
                                int32_t value) {
    if (ch == NULL || !ch->initialized) {
        return QDG_ERR_INVALID_ARG;
    }
    if (MsgSendPulse(ch->coid_self, (int)priority, (int)code, value) < 0) {
        return QDG_ERR_SYS;
    }
    atomic_fetch_add_explicit(&ch->pulses_delivered, 1ULL, memory_order_relaxed);
    return QDG_OK;
}

qdg_status_t qdg_ipc_receive(qdg_ipc_channel_t *ch,
                             qdg_recv_kind_t *out_kind,
                             qdg_rcvid_t *out_rcvid,
                             qdg_frame_t *out_msg,
                             qdg_pulse_t *out_pulse,
                             uint64_t timeout_ns) {
    if (ch == NULL || out_kind == NULL || out_rcvid == NULL ||
        out_msg == NULL || out_pulse == NULL || !ch->initialized) {
        return QDG_ERR_INVALID_ARG;
    }
    *out_kind = QDG_RECV_NONE;
    out_rcvid->id = (rcvid_t)-1;
    out_rcvid->generation = 0U;

    if (timeout_ns > 0ULL) {
        struct sigevent ev;
        SIGEV_UNBLOCK_INIT(&ev);
        uint64_t nsec = timeout_ns;
        if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, &ev, &nsec, NULL) < 0) {
            return QDG_ERR_SYS;
        }
    }

    qdg_qnx_recv_buf_t buf;
    memset(&buf, 0, sizeof(buf));
    struct _msg_info info;
    memset(&info, 0, sizeof(info));
    rcvid_t rcvid = MsgReceive(ch->chid, &buf, sizeof(buf), &info);
    if (rcvid < (rcvid_t)0) {
        if (errno == ETIMEDOUT) {
            return QDG_ERR_TIMEOUT;
        }
        return QDG_ERR_SYS;
    }
    if (rcvid == (rcvid_t)0) {
        if (buf.pulse.code == _PULSE_CODE_UNBLOCK) {
            /*
             * Extract full 64-bit rcvid_t via sival_ptr (64-bit on QNX OS 8.0)
             * and pass -1 to MsgError so the kernel preserves the client's
             * exact unblock reason (ETIMEDOUT, EINTR, etc.).
             */
            rcvid_t unblock_rcvid = (rcvid_t)(intptr_t)buf.pulse.value.sival_ptr;
            (void)MsgError(unblock_rcvid, -1);
            atomic_fetch_add_explicit(&ch->client_unblocks, 1ULL, memory_order_relaxed);
            out_pulse->code = QDG_PULSE_CLIENT_UNBLOCK;
            out_pulse->priority = (uint8_t)info.priority;
            out_pulse->reserved = 0U;
            out_pulse->value = (int32_t)(unblock_rcvid & 0x7FFFFFFFLL);
            out_pulse->rcvid_value = unblock_rcvid;
            *out_kind = QDG_RECV_PULSE;
            return QDG_OK;
        }
        if (buf.pulse.code == _PULSE_CODE_DISCONNECT) {
            (void)ConnectDetach(buf.pulse.scoid);
            return QDG_OK;
        }
        out_pulse->code = buf.pulse.code;
        out_pulse->priority = (uint8_t)info.priority;
        out_pulse->reserved = 0U;
        out_pulse->value = buf.pulse.value.sival_int;
        out_pulse->rcvid_value = (rcvid_t)buf.pulse.value.sival_int;
        *out_kind = QDG_RECV_PULSE;
        return QDG_OK;
    }

    qdg_status_t st = qdg_frame_verify(&buf.frame);
    if (st != QDG_OK) {
        atomic_fetch_add_explicit(&ch->msg_crc_rejected, 1ULL, memory_order_relaxed);
        (void)MsgError(rcvid, EBADMSG);
        return st;
    }

    *out_msg = buf.frame;
    out_rcvid->id = rcvid;
    *out_kind = QDG_RECV_MESSAGE;
    return QDG_OK;
}

qdg_status_t qdg_ipc_reply(qdg_ipc_channel_t *ch,
                           qdg_rcvid_t rcvid,
                           const qdg_frame_t *rep) {
    if (ch == NULL || rep == NULL || rcvid.id <= (rcvid_t)0) {
        return QDG_ERR_INVALID_ARG;
    }
    if (MsgReply(rcvid.id, 0L, rep, sizeof(*rep)) < 0) {
        return QDG_ERR_SYS;
    }
    atomic_fetch_add_explicit(&ch->msg_handled_ok, 1ULL, memory_order_relaxed);
    return QDG_OK;
}

qdg_status_t qdg_ipc_error(qdg_ipc_channel_t *ch,
                           qdg_rcvid_t rcvid,
                           int err_code) {
    if (ch == NULL || rcvid.id <= (rcvid_t)0) {
        return QDG_ERR_INVALID_ARG;
    }
    if (MsgError(rcvid.id, err_code) < 0) {
        return QDG_ERR_SYS;
    }
    return QDG_OK;
}

#else

/* =========================================================================
 * Portable Host POSIX Synchronous Rendezvous + Priority Pulse Fallback
 *   - Models QNX OS 8.0 64-bit rcvid_t, STATE_SEND / STATE_REPLY,
 *     server-side CRC-32C EBADMSG rejection, and _PULSE_CODE_UNBLOCK
 *     with zero heap allocations and CLOCK_MONOTONIC timeouts.
 * ========================================================================= */

static int qdg_cond_init_monotonic(pthread_cond_t *cv) {
#if defined(__APPLE__)
    return pthread_cond_init(cv, NULL);
#else
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) {
        return -1;
    }
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0) {
        (void)pthread_condattr_destroy(&attr);
        return -1;
    }
    int rc = pthread_cond_init(cv, &attr);
    (void)pthread_condattr_destroy(&attr);
    return rc;
#endif
}

static int qdg_cond_wait_until_ns(pthread_cond_t *cv,
                                  pthread_mutex_t *mtx,
                                  uint64_t deadline_ns) {
    uint64_t now_ns = qdg_clock_now_ns();
    if (now_ns >= deadline_ns) {
        return ETIMEDOUT;
    }
#if defined(__APPLE__)
    uint64_t rem_ns = deadline_ns - now_ns;
    struct timespec rel;
    rel.tv_sec = (time_t)(rem_ns / 1000000000ULL);
    rel.tv_nsec = (long)(rem_ns % 1000000000ULL);
    return pthread_cond_timedwait_relative_np(cv, mtx, &rel);
#else
    struct timespec abs_ts;
    abs_ts.tv_sec = (time_t)(deadline_ns / 1000000000ULL);
    abs_ts.tv_nsec = (long)(deadline_ns % 1000000000ULL);
    return pthread_cond_timedwait(cv, mtx, &abs_ts);
#endif
}

static void qdg_insert_pulse_locked(qdg_ipc_channel_t *ch,
                                    uint8_t priority,
                                    int8_t code,
                                    int32_t value,
                                    int64_t rcvid_value) {
    if (ch->pulse_count >= QDG_POSIX_PULSE_CAP) {
        return;
    }
    /* Insert keeping highest priority at index 0, FIFO within equal priority */
    size_t pos = ch->pulse_count;
    while (pos > 0U && ch->pulses[pos - 1U].priority < priority) {
        ch->pulses[pos] = ch->pulses[pos - 1U];
        --pos;
    }
    ch->pulses[pos].code = code;
    ch->pulses[pos].priority = priority;
    ch->pulses[pos].reserved = 0U;
    ch->pulses[pos].value = value;
    ch->pulses[pos].rcvid_value = rcvid_value;
    ch->pulse_count += 1U;
}

qdg_status_t qdg_ipc_channel_init(qdg_ipc_channel_t *ch) {
    if (ch == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(ch, 0, sizeof(*ch));
    if (pthread_mutex_init(&ch->lock, NULL) != 0) {
        return QDG_ERR_SYS;
    }
    if (qdg_cond_init_monotonic(&ch->server_cv) != 0) {
        (void)pthread_mutex_destroy(&ch->lock);
        return QDG_ERR_SYS;
    }
    for (size_t i = 0U; i < QDG_POSIX_SLOT_CAP; ++i) {
        ch->slots[i].state = QDG_SLOT_FREE;
        ch->slots[i].generation = 1U;
        if (qdg_cond_init_monotonic(&ch->slots[i].client_cv) != 0) {
            for (size_t j = 0U; j < i; ++j) {
                (void)pthread_cond_destroy(&ch->slots[j].client_cv);
            }
            (void)pthread_cond_destroy(&ch->server_cv);
            (void)pthread_mutex_destroy(&ch->lock);
            return QDG_ERR_SYS;
        }
    }
    atomic_init(&ch->msg_handled_ok, 0ULL);
    atomic_init(&ch->msg_crc_rejected, 0ULL);
    atomic_init(&ch->pulses_delivered, 0ULL);
    atomic_init(&ch->client_unblocks, 0ULL);
    ch->initialized = true;
    ch->closed = false;
    return QDG_OK;
}

void qdg_ipc_channel_close(qdg_ipc_channel_t *ch) {
    if (ch == NULL || !ch->initialized) {
        return;
    }
    (void)pthread_mutex_lock(&ch->lock);
    ch->closed = true;
    (void)pthread_cond_broadcast(&ch->server_cv);
    for (size_t i = 0U; i < QDG_POSIX_SLOT_CAP; ++i) {
        (void)pthread_cond_broadcast(&ch->slots[i].client_cv);
    }
    (void)pthread_mutex_unlock(&ch->lock);
}

void qdg_ipc_channel_destroy(qdg_ipc_channel_t *ch) {
    if (ch == NULL || !ch->initialized) {
        return;
    }
    qdg_ipc_channel_close(ch);
    for (size_t i = 0U; i < QDG_POSIX_SLOT_CAP; ++i) {
        (void)pthread_cond_destroy(&ch->slots[i].client_cv);
    }
    (void)pthread_cond_destroy(&ch->server_cv);
    (void)pthread_mutex_destroy(&ch->lock);
    ch->initialized = false;
}

qdg_status_t qdg_ipc_send(qdg_ipc_channel_t *ch,
                          const qdg_frame_t *req,
                          qdg_frame_t *out_rep,
                          uint64_t timeout_ns) {
    if (ch == NULL || req == NULL || out_rep == NULL || !ch->initialized) {
        return QDG_ERR_INVALID_ARG;
    }

    (void)pthread_mutex_lock(&ch->lock);
    if (ch->closed) {
        (void)pthread_mutex_unlock(&ch->lock);
        return QDG_ERR_CLOSED;
    }

    size_t slot_idx = QDG_POSIX_SLOT_CAP;
    for (size_t i = 0U; i < QDG_POSIX_SLOT_CAP; ++i) {
        if (ch->slots[i].state == QDG_SLOT_FREE) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == QDG_POSIX_SLOT_CAP) {
        (void)pthread_mutex_unlock(&ch->lock);
        return QDG_ERR_CAPACITY;
    }

    qdg_posix_slot_t *slot = &ch->slots[slot_idx];
    slot->generation += 1U;
    slot->req = *req;
    memset(&slot->rep, 0, sizeof(slot->rep));
    slot->err_code = 0;
    slot->state = QDG_SLOT_SEND_PENDING;

    const uint64_t deadline_ns = (timeout_ns > 0ULL)
        ? (qdg_clock_now_ns() + timeout_ns)
        : UINT64_MAX;

    (void)pthread_cond_signal(&ch->server_cv);

    qdg_status_t result = QDG_OK;
    while (!ch->closed &&
           (slot->state == QDG_SLOT_SEND_PENDING || slot->state == QDG_SLOT_IN_REPLY)) {
        if (timeout_ns > 0ULL) {
            int wrc = qdg_cond_wait_until_ns(&slot->client_cv, &ch->lock, deadline_ns);
            if (wrc == ETIMEDOUT &&
                (slot->state == QDG_SLOT_SEND_PENDING || slot->state == QDG_SLOT_IN_REPLY)) {
                if (slot->state == QDG_SLOT_IN_REPLY) {
                    int64_t synthetic_rcvid = ((int64_t)slot->generation << 32) | (int64_t)(slot_idx + 1U);
                    qdg_insert_pulse_locked(
                        ch,
                        req->priority,
                        QDG_PULSE_CLIENT_UNBLOCK,
                        (int32_t)(slot_idx + 1U),
                        synthetic_rcvid
                    );
                    atomic_fetch_add_explicit(&ch->client_unblocks, 1ULL, memory_order_relaxed);
                    (void)pthread_cond_signal(&ch->server_cv);
                }
                slot->state = QDG_SLOT_FREE;
                (void)pthread_mutex_unlock(&ch->lock);
                return QDG_ERR_TIMEOUT;
            }
        } else {
            (void)pthread_cond_wait(&slot->client_cv, &ch->lock);
        }
    }

    if (ch->closed && slot->state != QDG_SLOT_REPLY_READY) {
        slot->state = QDG_SLOT_FREE;
        result = QDG_ERR_CLOSED;
    } else if (slot->state == QDG_SLOT_REPLY_READY) {
        *out_rep = slot->rep;
        slot->state = QDG_SLOT_FREE;
        result = qdg_frame_verify(out_rep);
    } else if (slot->state == QDG_SLOT_ERROR_READY) {
        int err = slot->err_code;
        slot->state = QDG_SLOT_FREE;
        if (err == EBADMSG) {
            result = QDG_ERR_CRC_MISMATCH;
        } else if (err == ETIMEDOUT) {
            result = QDG_ERR_TIMEOUT;
        } else {
            result = QDG_ERR_SYS;
        }
    } else {
        slot->state = QDG_SLOT_FREE;
        result = QDG_ERR_SYS;
    }

    (void)pthread_mutex_unlock(&ch->lock);
    return result;
}

qdg_status_t qdg_ipc_send_pulse(qdg_ipc_channel_t *ch,
                                uint8_t priority,
                                int8_t code,
                                int32_t value) {
    if (ch == NULL || !ch->initialized) {
        return QDG_ERR_INVALID_ARG;
    }
    (void)pthread_mutex_lock(&ch->lock);
    if (ch->closed) {
        (void)pthread_mutex_unlock(&ch->lock);
        return QDG_ERR_CLOSED;
    }
    if (ch->pulse_count >= QDG_POSIX_PULSE_CAP) {
        (void)pthread_mutex_unlock(&ch->lock);
        return QDG_ERR_CAPACITY;
    }
    qdg_insert_pulse_locked(ch, priority, code, value, (int64_t)value);
    atomic_fetch_add_explicit(&ch->pulses_delivered, 1ULL, memory_order_relaxed);
    (void)pthread_cond_signal(&ch->server_cv);
    (void)pthread_mutex_unlock(&ch->lock);
    return QDG_OK;
}

static size_t qdg_find_highest_prio_send_locked(const qdg_ipc_channel_t *ch) {
    size_t best_idx = QDG_POSIX_SLOT_CAP;
    uint8_t best_prio = 0U;
    for (size_t i = 0U; i < QDG_POSIX_SLOT_CAP; ++i) {
        if (ch->slots[i].state == QDG_SLOT_SEND_PENDING) {
            uint8_t p = ch->slots[i].req.priority;
            if (best_idx == QDG_POSIX_SLOT_CAP || p > best_prio) {
                best_idx = i;
                best_prio = p;
            }
        }
    }
    return best_idx;
}

qdg_status_t qdg_ipc_receive(qdg_ipc_channel_t *ch,
                             qdg_recv_kind_t *out_kind,
                             qdg_rcvid_t *out_rcvid,
                             qdg_frame_t *out_msg,
                             qdg_pulse_t *out_pulse,
                             uint64_t timeout_ns) {
    if (ch == NULL || out_kind == NULL || out_rcvid == NULL ||
        out_msg == NULL || out_pulse == NULL || !ch->initialized) {
        return QDG_ERR_INVALID_ARG;
    }
    *out_kind = QDG_RECV_NONE;
    out_rcvid->id = -1LL;
    out_rcvid->generation = 0U;

    const uint64_t deadline_ns = (timeout_ns > 0ULL)
        ? (qdg_clock_now_ns() + timeout_ns)
        : UINT64_MAX;

    (void)pthread_mutex_lock(&ch->lock);
    for (;;) {
        size_t msg_idx = qdg_find_highest_prio_send_locked(ch);
        bool has_pulse = (ch->pulse_count > 0U);
        bool has_msg = (msg_idx < QDG_POSIX_SLOT_CAP);

        if (has_pulse && (!has_msg || ch->pulses[0].priority >= ch->slots[msg_idx].req.priority)) {
            *out_pulse = ch->pulses[0];
            for (size_t k = 1U; k < ch->pulse_count; ++k) {
                ch->pulses[k - 1U] = ch->pulses[k];
            }
            ch->pulse_count -= 1U;
            *out_kind = QDG_RECV_PULSE;
            (void)pthread_mutex_unlock(&ch->lock);
            return QDG_OK;
        }

        if (has_msg) {
            qdg_posix_slot_t *slot = &ch->slots[msg_idx];
            qdg_frame_t candidate = slot->req;
            uint32_t gen = slot->generation;

            qdg_status_t vst = qdg_frame_verify(&candidate);
            if (vst != QDG_OK) {
                atomic_fetch_add_explicit(&ch->msg_crc_rejected, 1ULL, memory_order_relaxed);
                slot->err_code = EBADMSG;
                slot->state = QDG_SLOT_ERROR_READY;
                (void)pthread_cond_signal(&slot->client_cv);
                (void)pthread_mutex_unlock(&ch->lock);
                return vst;
            }

            slot->state = QDG_SLOT_IN_REPLY;
            *out_msg = candidate;
            /* Pack generation into upper 32 bits to mirror QNX OS 8.0 64-bit rcvid_t */
            out_rcvid->id = ((int64_t)gen << 32) | (int64_t)(msg_idx + 1U);
            out_rcvid->generation = gen;
            *out_kind = QDG_RECV_MESSAGE;
            (void)pthread_mutex_unlock(&ch->lock);
            return QDG_OK;
        }

        if (ch->closed) {
            (void)pthread_mutex_unlock(&ch->lock);
            return QDG_ERR_CLOSED;
        }

        if (timeout_ns > 0ULL) {
            int wrc = qdg_cond_wait_until_ns(&ch->server_cv, &ch->lock, deadline_ns);
            if (wrc == ETIMEDOUT &&
                ch->pulse_count == 0U &&
                qdg_find_highest_prio_send_locked(ch) == QDG_POSIX_SLOT_CAP) {
                (void)pthread_mutex_unlock(&ch->lock);
                return QDG_ERR_TIMEOUT;
            }
        } else {
            (void)pthread_cond_wait(&ch->server_cv, &ch->lock);
        }
    }
}

qdg_status_t qdg_ipc_reply(qdg_ipc_channel_t *ch,
                           qdg_rcvid_t rcvid,
                           const qdg_frame_t *rep) {
    if (ch == NULL || rep == NULL || !ch->initialized || rcvid.id <= 0LL) {
        return QDG_ERR_INVALID_ARG;
    }
    uint64_t low = (uint64_t)rcvid.id & 0xFFFFFFFFULL;
    if (low == 0ULL || low > QDG_POSIX_SLOT_CAP) {
        return QDG_ERR_INVALID_ARG;
    }
    size_t idx = (size_t)(low - 1ULL);

    (void)pthread_mutex_lock(&ch->lock);
    qdg_posix_slot_t *slot = &ch->slots[idx];
    if (slot->generation != rcvid.generation || slot->state != QDG_SLOT_IN_REPLY) {
        (void)pthread_mutex_unlock(&ch->lock);
        return QDG_ERR_UNBLOCKED;
    }
    slot->rep = *rep;
    slot->state = QDG_SLOT_REPLY_READY;
    atomic_fetch_add_explicit(&ch->msg_handled_ok, 1ULL, memory_order_relaxed);
    (void)pthread_cond_signal(&slot->client_cv);
    (void)pthread_mutex_unlock(&ch->lock);
    return QDG_OK;
}

qdg_status_t qdg_ipc_error(qdg_ipc_channel_t *ch,
                           qdg_rcvid_t rcvid,
                           int err_code) {
    if (ch == NULL || !ch->initialized || rcvid.id <= 0LL) {
        return QDG_ERR_INVALID_ARG;
    }
    uint64_t low = (uint64_t)rcvid.id & 0xFFFFFFFFULL;
    if (low == 0ULL || low > QDG_POSIX_SLOT_CAP) {
        return QDG_ERR_INVALID_ARG;
    }
    size_t idx = (size_t)(low - 1ULL);

    (void)pthread_mutex_lock(&ch->lock);
    qdg_posix_slot_t *slot = &ch->slots[idx];
    if (slot->generation != rcvid.generation || slot->state != QDG_SLOT_IN_REPLY) {
        (void)pthread_mutex_unlock(&ch->lock);
        return QDG_ERR_UNBLOCKED;
    }
    slot->err_code = err_code;
    slot->state = QDG_SLOT_ERROR_READY;
    (void)pthread_cond_signal(&slot->client_cv);
    (void)pthread_mutex_unlock(&ch->lock);
    return QDG_OK;
}

#endif /* __QNXNTO__ */
