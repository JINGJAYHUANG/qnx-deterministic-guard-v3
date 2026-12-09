#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE 1
#endif
#include "qnx_detguard.h"
#include <string.h>

static void qdg_emit_diag_frame(qdg_watchdog_t *wd,
                                uint32_t subject_node_id,
                                qdg_safety_state_t new_state,
                                uint32_t reason_code,
                                uint64_t now_ns) {
    if (wd->blackbox_ring == NULL) {
        return;
    }
    uint8_t diag_payload[16];
    memset(diag_payload, 0, sizeof(diag_payload));
    uint32_t st_u32 = (uint32_t)new_state;
    memcpy(&diag_payload[0], &st_u32, sizeof(st_u32));
    memcpy(&diag_payload[4], &reason_code, sizeof(reason_code));
    memcpy(&diag_payload[8], &subject_node_id, sizeof(subject_node_id));
    memcpy(&diag_payload[12], &wd->crc_faults_observed, sizeof(wd->crc_faults_observed));

    wd->telemetry_seq += 1ULL;
    qdg_frame_t diag;
    if (qdg_frame_pack(&diag,
                       (uint8_t)QDG_MSG_WATCHDOG_DIAG,
                       63U,
                       0U,
                       wd->telemetry_seq,
                       now_ns,
                       diag_payload,
                       sizeof(diag_payload)) == QDG_OK) {
        (void)qdg_ring_push(wd->blackbox_ring, &diag);
    }
}

static void qdg_transition_state(qdg_watchdog_t *wd,
                                 qdg_safety_state_t next_state,
                                 uint32_t subject_node_id,
                                 uint32_t reason_code,
                                 uint64_t now_ns) {
    /* SAFE_HALT is latching until explicit re-initialization */
    if (wd->state == QDG_STATE_SAFE_HALT) {
        return;
    }
    if (wd->state != next_state) {
        wd->state = next_state;
        wd->state_entered_ns = now_ns;
        qdg_emit_diag_frame(wd, subject_node_id, next_state, reason_code, now_ns);
    }
}

void qdg_watchdog_init(qdg_watchdog_t *wd,
                       uint32_t crc_fault_budget,
                       qdg_ring_t *blackbox_ring,
                       uint64_t now_ns) {
    if (wd == NULL) {
        return;
    }
    memset(wd, 0, sizeof(*wd));
    wd->state = QDG_STATE_INIT;
    wd->crc_fault_budget = (crc_fault_budget == 0U) ? 1U : crc_fault_budget;
    wd->blackbox_ring = blackbox_ring;
    wd->state_entered_ns = now_ns;
}

qdg_status_t qdg_watchdog_register_task(qdg_watchdog_t *wd,
                                        uint32_t node_id,
                                        const char *name,
                                        uint8_t priority,
                                        uint64_t deadline_ns,
                                        uint32_t max_misses_before_halt,
                                        uint64_t now_ns) {
    if (wd == NULL || name == NULL || node_id == 0U ||
        priority == 0U || deadline_ns == 0ULL || max_misses_before_halt == 0U) {
        return QDG_ERR_INVALID_ARG;
    }
    if (wd->task_count >= QDG_MAX_SUPERVISED_TASKS) {
        return QDG_ERR_CAPACITY;
    }
    for (uint32_t i = 0U; i < wd->task_count; ++i) {
        if (wd->tasks[i].node_id == node_id) {
            return QDG_ERR_INVALID_ARG;
        }
    }

    qdg_task_watch_t *slot = &wd->tasks[wd->task_count];
    memset(slot, 0, sizeof(*slot));
    slot->registered = true;
    slot->node_id = node_id;
    slot->priority = priority;

    size_t nlen = strlen(name);
    if (nlen >= QDG_TASK_NAME_MAX) {
        nlen = QDG_TASK_NAME_MAX - 1U;
    }
    memcpy(slot->name, name, nlen);
    slot->name[nlen] = '\0';

    slot->deadline_ns = deadline_ns;
    slot->last_heartbeat_ns = now_ns;
    slot->last_seq_no = 0ULL;
    slot->consecutive_misses = 0U;
    slot->max_misses_before_halt = max_misses_before_halt;

    wd->task_count += 1U;
    if (wd->state == QDG_STATE_INIT) {
        qdg_transition_state(wd, QDG_STATE_NOMINAL, node_id, 100U, now_ns);
    }
    return QDG_OK;
}

qdg_status_t qdg_watchdog_ingest_frame(qdg_watchdog_t *wd,
                                       const qdg_frame_t *frame,
                                       uint64_t now_ns) {
    if (wd == NULL || frame == NULL) {
        return QDG_ERR_INVALID_ARG;
    }

    qdg_status_t vst = qdg_frame_verify(frame);
    if (vst != QDG_OK) {
        wd->crc_faults_observed += 1U;
        if (wd->crc_faults_observed >= wd->crc_fault_budget) {
            qdg_transition_state(wd, QDG_STATE_SAFE_HALT, frame->node_id, 901U, now_ns);
        } else {
            qdg_transition_state(wd, QDG_STATE_DEGRADED, frame->node_id, 501U, now_ns);
        }
        return vst;
    }

    qdg_task_watch_t *target = NULL;
    for (uint32_t i = 0U; i < wd->task_count; ++i) {
        if (wd->tasks[i].node_id == frame->node_id) {
            target = &wd->tasks[i];
            break;
        }
    }
    if (target == NULL) {
        return QDG_ERR_INVALID_ARG;
    }

    /* Strictly monotonic sequence check prevents stuck/replayed sensor packets */
    if (frame->seq_no <= target->last_seq_no) {
        target->total_faults += 1U;
        qdg_transition_state(wd, QDG_STATE_DEGRADED, target->node_id, 502U, now_ns);
        return QDG_ERR_SEQ_REPLAY;
    }

    target->last_seq_no = frame->seq_no;
    target->last_heartbeat_ns = now_ns;
    target->consecutive_misses = 0U;
    target->total_heartbeats += 1U;

    if (wd->blackbox_ring != NULL) {
        (void)qdg_ring_push(wd->blackbox_ring, frame);
    }

    /* Recover from DEGRADED to NOMINAL only if zero CRC faults, zero CPU overruns & 0 misses */
    if (wd->state == QDG_STATE_DEGRADED &&
        wd->crc_faults_observed == 0U &&
        wd->cpu_overruns_observed == 0U) {
        bool all_healthy = true;
        for (uint32_t i = 0U; i < wd->task_count; ++i) {
            if (wd->tasks[i].consecutive_misses > 0U) {
                all_healthy = false;
                break;
            }
        }
        if (all_healthy) {
            qdg_transition_state(wd, QDG_STATE_NOMINAL, target->node_id, 200U, now_ns);
        }
    }
    return QDG_OK;
}

void qdg_watchdog_record_cpu_overrun(qdg_watchdog_t *wd,
                                     uint32_t subject_node_id,
                                     uint64_t now_ns) {
    if (wd == NULL) {
        return;
    }
    wd->cpu_overruns_observed += 1U;
    if (wd->cpu_overruns_observed >= 2U) {
        qdg_transition_state(wd, QDG_STATE_SAFE_HALT, subject_node_id, 903U, now_ns);
    } else {
        qdg_transition_state(wd, QDG_STATE_DEGRADED, subject_node_id, 504U, now_ns);
    }
}

qdg_safety_state_t qdg_watchdog_poll(qdg_watchdog_t *wd, uint64_t now_ns) {
    if (wd == NULL || wd->state == QDG_STATE_SAFE_HALT) {
        return (wd != NULL) ? wd->state : QDG_STATE_SAFE_HALT;
    }

    bool any_degraded = (wd->crc_faults_observed > 0U || wd->cpu_overruns_observed > 0U);
    for (uint32_t i = 0U; i < wd->task_count; ++i) {
        qdg_task_watch_t *t = &wd->tasks[i];
        uint64_t elapsed = qdg_ns_delta(t->last_heartbeat_ns, now_ns);
        if (elapsed > t->deadline_ns) {
            uint64_t missed_windows = elapsed / t->deadline_ns;
            uint32_t misses = (missed_windows > 0xFFFFFFFFULL)
                ? 0xFFFFFFFFU
                : (uint32_t)missed_windows;
            if (misses > t->consecutive_misses) {
                t->total_faults += (misses - t->consecutive_misses);
                t->consecutive_misses = misses;
            }
            if (t->consecutive_misses >= t->max_misses_before_halt) {
                qdg_transition_state(wd, QDG_STATE_SAFE_HALT, t->node_id, 902U, now_ns);
                return wd->state;
            }
            any_degraded = true;
        }
    }

    if (any_degraded && wd->state == QDG_STATE_NOMINAL) {
        qdg_transition_state(wd, QDG_STATE_DEGRADED, 0U, 503U, now_ns);
    }
    return wd->state;
}

const char *qdg_safety_state_str(qdg_safety_state_t state) {
    switch (state) {
        case QDG_STATE_INIT:      return "INIT";
        case QDG_STATE_NOMINAL:   return "NOMINAL";
        case QDG_STATE_DEGRADED:  return "DEGRADED";
        case QDG_STATE_SAFE_HALT: return "SAFE_HALT";
        default:                  return "UNKNOWN";
    }
}
