/*
 * qdg_aps_sandbox.c — QNX SDP 8.0 Adaptive Partitioning (APS) CPU Budget,
 * Critical-Thread Bankruptcy Detector & procmgr_ability() Least-Privilege Sandbox.
 *
 * Zero dynamic heap allocation (0 malloc/calloc/realloc/free).
 */
#include "qnx_detguard.h"
#include <string.h>

qdg_status_t qdg_aps_init(qdg_aps_scheduler_t *aps, uint16_t window_size_ms, uint64_t now_ns) {
    if (aps == NULL || window_size_ms < 10U || window_size_ms > 500U) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(aps, 0, sizeof(*aps));
    aps->window_size_ms = window_size_ms;
    aps->partition_count = 1U; /* Partition 0 is always QNX "System" */
    aps->system_remaining_pct = 100U;
    aps->window_start_ns = now_ns;

    aps->partitions[0].active = true;
    aps->partitions[0].aps_id = 0;
    aps->partitions[0].budget_pct = 100U;
    aps->partitions[0].critical_budget_ms = 0U;
    memcpy(aps->partitions[0].name, "System", 7U);
    return QDG_OK;
}

qdg_status_t qdg_aps_create_partition(qdg_aps_scheduler_t *aps,
                                      const char *name,
                                      uint8_t budget_pct,
                                      uint16_t critical_budget_ms,
                                      int16_t *out_aps_id) {
    if (aps == NULL || name == NULL || name[0] == '\0' || budget_pct == 0U) {
        return QDG_ERR_INVALID_ARG;
    }
    if (critical_budget_ms > aps->window_size_ms) {
        return QDG_ERR_INVALID_ARG;
    }
    if (aps->partition_count >= QDG_APS_MAX_PARTITIONS) {
        return QDG_ERR_CAPACITY;
    }
    /* QNX Safety Rule: Never starve Partition 0 ("System") below QDG_APS_MIN_SYSTEM_PCT (10%) */
    if ((uint32_t)aps->system_remaining_pct < (uint32_t)budget_pct + QDG_APS_MIN_SYSTEM_PCT) {
        return QDG_ERR_CAPACITY;
    }

    int16_t assigned_id = (int16_t)aps->partition_count;

#if defined(__QNXNTO__)
    sched_aps_create_parms parms;
    memset(&parms, 0, sizeof(parms));
    parms.name = (char *)name;
    parms.budget_percent = budget_pct;
    parms.critical_budget_ms = (int16_t)critical_budget_ms;
    if (SchedCtl(SCHED_APS_CREATE_PARTITION, &parms, sizeof(parms)) != 0) {
        return QDG_ERR_SYS;
    }
    assigned_id = parms.id;
#endif

    qdg_aps_partition_t *slot = &aps->partitions[aps->partition_count];
    memset(slot, 0, sizeof(*slot));
    slot->active = true;
    slot->aps_id = assigned_id;
    slot->budget_pct = budget_pct;
    slot->critical_budget_ms = critical_budget_ms;

    size_t nlen = strlen(name);
    if (nlen >= QDG_TASK_NAME_MAX) {
        nlen = QDG_TASK_NAME_MAX - 1U;
    }
    memcpy(slot->name, name, nlen);
    slot->name[nlen] = '\0';

    aps->system_remaining_pct = (uint8_t)(aps->system_remaining_pct - budget_pct);
    aps->partitions[0].budget_pct = aps->system_remaining_pct;
    aps->partition_count = (uint8_t)(aps->partition_count + 1U);

    if (out_aps_id != NULL) {
        *out_aps_id = assigned_id;
    }
    return QDG_OK;
}

qdg_status_t qdg_aps_account_slice(qdg_aps_scheduler_t *aps,
                                   int16_t aps_id,
                                   uint64_t exec_ns,
                                   bool is_critical_thread,
                                   uint64_t now_ns,
                                   bool *out_bankrupt) {
    if (aps == NULL || aps_id < 0 || (uint8_t)aps_id >= aps->partition_count) {
        return QDG_ERR_INVALID_ARG;
    }

    uint64_t win_ns = (uint64_t)aps->window_size_ms * 1000000ULL;
    if (qdg_ns_delta(aps->window_start_ns, now_ns) >= win_ns) {
        aps->window_start_ns = now_ns;
        for (uint8_t i = 0U; i < aps->partition_count; ++i) {
            aps->partitions[i].window_used_ns = 0ULL;
            aps->partitions[i].critical_used_ns = 0ULL;
        }
    }

    qdg_aps_partition_t *p = &aps->partitions[aps_id];
    p->window_used_ns += exec_ns;
    if (is_critical_thread) {
        p->critical_used_ns += exec_ns;
        uint64_t crit_cap_ns = (uint64_t)p->critical_budget_ms * 1000000ULL;
        if (p->critical_budget_ms > 0U && p->critical_used_ns > crit_cap_ns) {
            p->bankrupt_latched = true;
        }
    }

    if (out_bankrupt != NULL) {
        *out_bankrupt = p->bankrupt_latched;
    }
    return QDG_OK;
}

qdg_status_t qdg_sandbox_lock_least_privilege(qdg_aps_scheduler_t *aps) {
    if (aps == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
#if defined(__QNXNTO__)
    /* Permanently drop fork, spawn, physical-memory mapping, and raw I/O abilities */
    int rc = procmgr_ability(
        0,
        PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK,
        PROCMGR_AID_FORK,
        PROCMGR_AID_SPAWN,
        PROCMGR_AID_MEM_PHYS,
        PROCMGR_AID_IO,
        PROCMGR_AID_EOL
    );
    if (rc != 0) {
        return QDG_ERR_SYS;
    }
#endif
    aps->abilities_locked = true;
    return QDG_OK;
}
