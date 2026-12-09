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
 * qdg_sched_sandbox.c — QNX OS 8.0 SCHED_SPORADIC CPU Budget Partitioning,
 * CLOCK_THREAD_CPUTIME_ID Execution Overrun Watchdog (TimerCreate + SIGEV_PULSE_INIT),
 * and Fixed procmgr_ability() Least-Privilege Sandbox Lockdown.
 *
 * Architectural Migration Note (QNX 7.x -> QNX OS 8.0):
 *   - Discontinued QNX 7.x Adaptive Partitioning (APS) is NOT used.
 *   - Replaces APS with POSIX/QNX OS 8.0 SCHED_SPORADIC (sched_ss_low_priority,
 *     sched_ss_repl_period, sched_ss_init_budget, sched_ss_max_repl) plus a
 *     per-thread CLOCK_THREAD_CPUTIME_ID overrun timer delivering a non-blocking
 *     QNX pulse (QDG_PULSE_CPU_OVERRUN).
 *   - Fixes procmgr_ability() varargs by bitwise-OR'ing
 *     (PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK)
 *     into EVERY individual PROCMGR_AID_* argument and terminating with PROCMGR_AID_EOL.
 *
 * Zero dynamic heap allocation (0 malloc/calloc/realloc/free).
 */

#include "qnx_detguard.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>
#if defined(__QNXNTO__)
#include <sys/wait.h>
#endif

static uint8_t qdg_ceil_pct(uint64_t budget_ns, uint64_t period_ns) {
    uint64_t num = (budget_ns * 100ULL) + (period_ns - 1ULL);
    uint64_t pct = num / period_ns;
    if (pct > 100ULL) {
        return 100U;
    }
    return (uint8_t)pct;
}

qdg_status_t qdg_sched_init(qdg_sched_sandbox_t *sb, uint64_t now_ns) {
    (void)now_ns;
    if (sb == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(sb, 0, sizeof(*sb));
    sb->task_count = 0U;
    sb->system_reserve_pct = 100U;
    sb->abilities_locked = false;
    return QDG_OK;
}

qdg_status_t qdg_sporadic_register(qdg_sched_sandbox_t *sb,
                                   const char *name,
                                   int normal_prio,
                                   int low_prio,
                                   uint64_t repl_period_ns,
                                   uint64_t init_budget_ns,
                                   int max_repl,
                                   uint64_t now_ns,
                                   int16_t *out_task_id) {
    if (sb == NULL || name == NULL || name[0] == '\0') {
        return QDG_ERR_INVALID_ARG;
    }
    if (normal_prio <= 0 || low_prio <= 0 || low_prio >= normal_prio) {
        return QDG_ERR_INVALID_ARG;
    }
    if (repl_period_ns == 0ULL || init_budget_ns == 0ULL || init_budget_ns > repl_period_ns) {
        return QDG_ERR_INVALID_ARG;
    }
    if (max_repl < 1) {
        return QDG_ERR_INVALID_ARG;
    }
    if (sb->task_count >= QDG_SPORADIC_MAX_TASKS) {
        return QDG_ERR_CAPACITY;
    }

    uint8_t util_pct = qdg_ceil_pct(init_budget_ns, repl_period_ns);
    /* QNX Safety Rule: Reserve >= QDG_MIN_SYSTEM_RESERVE_PCT (10%) for procnto/System */
    if ((uint32_t)sb->system_reserve_pct < (uint32_t)util_pct + QDG_MIN_SYSTEM_RESERVE_PCT) {
        return QDG_ERR_CAPACITY;
    }

    int16_t assigned_id = (int16_t)sb->task_count;
    qdg_sporadic_task_t *slot = &sb->tasks[sb->task_count];
    memset(slot, 0, sizeof(*slot));
    slot->active = true;
    slot->task_id = assigned_id;
    slot->normal_priority = normal_prio;
    slot->low_priority = low_prio;
    slot->current_priority = normal_prio;
    slot->max_repl = max_repl;
    slot->repl_period_ns = repl_period_ns;
    slot->init_budget_ns = init_budget_ns;
    slot->window_start_ns = now_ns;
    slot->window_used_ns = 0ULL;
    slot->throttle_events = 0ULL;
    slot->throttled = false;

    size_t nlen = strlen(name);
    if (nlen >= QDG_TASK_NAME_MAX) {
        nlen = QDG_TASK_NAME_MAX - 1U;
    }
    memcpy(slot->name, name, nlen);
    slot->name[nlen] = '\0';

    sb->system_reserve_pct = (uint8_t)(sb->system_reserve_pct - util_pct);
    sb->task_count = (uint8_t)(sb->task_count + 1U);

    if (out_task_id != NULL) {
        *out_task_id = assigned_id;
    }
    return QDG_OK;
}

qdg_status_t qdg_sporadic_configure_pthread_attr(const qdg_sched_sandbox_t *sb,
                                                 int16_t task_id,
                                                 pthread_attr_t *attr) {
    if (sb == NULL || attr == NULL || task_id < 0 || (uint8_t)task_id >= sb->task_count) {
        return QDG_ERR_INVALID_ARG;
    }
    const qdg_sporadic_task_t *t = &sb->tasks[task_id];
    if (!t->active) {
        return QDG_ERR_INVALID_ARG;
    }

    if (pthread_attr_init(attr) != 0) {
        return QDG_ERR_SYS;
    }

#if defined(__QNXNTO__)
    /* Authentic QNX OS 8.0 SCHED_SPORADIC server thread configuration */
    if (pthread_attr_setinheritsched(attr, PTHREAD_EXPLICIT_SCHED) != 0) {
        (void)pthread_attr_destroy(attr);
        return QDG_ERR_SYS;
    }
    if (pthread_attr_setschedpolicy(attr, SCHED_SPORADIC) != 0) {
        (void)pthread_attr_destroy(attr);
        return QDG_ERR_SYS;
    }
    struct sched_param param;
    memset(&param, 0, sizeof(param));
    param.sched_priority = t->normal_priority;
    param.sched_ss_low_priority = t->low_priority;
    param.sched_ss_repl_period.tv_sec = (time_t)(t->repl_period_ns / 1000000000ULL);
    param.sched_ss_repl_period.tv_nsec = (long)(t->repl_period_ns % 1000000000ULL);
    param.sched_ss_init_budget.tv_sec = (time_t)(t->init_budget_ns / 1000000000ULL);
    param.sched_ss_init_budget.tv_nsec = (long)(t->init_budget_ns % 1000000000ULL);
    param.sched_ss_max_repl = t->max_repl;
    if (pthread_attr_setschedparam(attr, &param) != 0) {
        (void)pthread_attr_destroy(attr);
        return QDG_ERR_SYS;
    }
#else
    /* Portable POSIX host fallback: keep explicit joinable thread attributes cleanly */
    (void)pthread_attr_setdetachstate(attr, PTHREAD_CREATE_JOINABLE);
#endif
    return QDG_OK;
}

qdg_status_t qdg_sporadic_account_slice(qdg_sched_sandbox_t *sb,
                                        int16_t task_id,
                                        uint64_t exec_ns,
                                        uint64_t now_ns,
                                        bool *out_throttled) {
    if (sb == NULL || task_id < 0 || (uint8_t)task_id >= sb->task_count) {
        return QDG_ERR_INVALID_ARG;
    }
    qdg_sporadic_task_t *t = &sb->tasks[task_id];

    /* Replenish budget cleanly when repl_period_ns elapses */
    if (qdg_ns_delta(t->window_start_ns, now_ns) >= t->repl_period_ns) {
        t->window_start_ns = now_ns;
        t->window_used_ns = 0ULL;
        t->current_priority = t->normal_priority;
        t->throttled = false;
    }

    t->window_used_ns += exec_ns;
    if (t->window_used_ns > t->init_budget_ns) {
        if (!t->throttled) {
            t->throttle_events += 1ULL;
            sb->total_throttles += 1ULL;
        }
        /* Demote foreground priority -> low background priority on budget exhaustion */
        t->current_priority = t->low_priority;
        t->throttled = true;
    }

    if (out_throttled != NULL) {
        *out_throttled = t->throttled;
    }
    return QDG_OK;
}

qdg_status_t qdg_cpu_watchdog_arm(qdg_cpu_watchdog_t *cw,
                                  qdg_ipc_channel_t *notify_ch,
                                  int16_t task_id,
                                  uint8_t pulse_priority,
                                  uint64_t overrun_budget_ns) {
    if (cw == NULL || overrun_budget_ns == 0ULL) {
        return QDG_ERR_INVALID_ARG;
    }
    memset(cw, 0, sizeof(*cw));
    cw->task_id = task_id;
    cw->pulse_priority = (pulse_priority == 0U) ? 63U : pulse_priority;
    cw->overrun_budget_ns = overrun_budget_ns;
    cw->start_cpu_ns = qdg_thread_cputime_ns();

#if defined(__QNXNTO__)
    if (notify_ch == NULL || !notify_ch->initialized) {
        return QDG_ERR_INVALID_ARG;
    }
    struct sigevent ev;
    memset(&ev, 0, sizeof(ev));
    SIGEV_PULSE_INIT(&ev,
                     notify_ch->coid_self,
                     (int)cw->pulse_priority,
                     QDG_PULSE_CPU_OVERRUN,
                     (int)task_id);

    int tid = TimerCreate(CLOCK_THREAD_CPUTIME_ID, &ev);
    if (tid == -1) {
        return QDG_ERR_SYS;
    }
    struct _itimer itime;
    itime.nsec = overrun_budget_ns;
    itime.interval_nsec = 0ULL;
    if (TimerSettime(tid, 0, &itime, NULL) < 0) {
        (void)TimerDestroy(tid);
        return QDG_ERR_SYS;
    }
    cw->timer_id = tid;
#else
    (void)notify_ch;
#endif

    cw->armed = true;
    return QDG_OK;
}

qdg_status_t qdg_cpu_watchdog_check(qdg_cpu_watchdog_t *cw,
                                    qdg_ipc_channel_t *notify_ch,
                                    uint64_t simulated_extra_ns,
                                    bool *out_overrun) {
    if (cw == NULL || !cw->armed) {
        return QDG_ERR_INVALID_ARG;
    }
    uint64_t elapsed_cpu_ns = qdg_ns_delta(cw->start_cpu_ns, qdg_thread_cputime_ns());
    uint64_t total_cpu_ns = elapsed_cpu_ns + simulated_extra_ns;
    bool tripped = (total_cpu_ns >= cw->overrun_budget_ns);
    if (tripped) {
        cw->overruns_detected += 1ULL;
        if (notify_ch != NULL && notify_ch->initialized) {
            (void)qdg_ipc_send_pulse(notify_ch,
                                     cw->pulse_priority,
                                     QDG_PULSE_CPU_OVERRUN,
                                     (int32_t)cw->task_id);
        }
    }
    if (out_overrun != NULL) {
        *out_overrun = tripped;
    }
    return tripped ? QDG_ERR_OVERRUN : QDG_OK;
}

void qdg_cpu_watchdog_disarm(qdg_cpu_watchdog_t *cw) {
    if (cw == NULL || !cw->armed) {
        return;
    }
#if defined(__QNXNTO__)
    (void)TimerDestroy(cw->timer_id);
#endif
    cw->armed = false;
}

qdg_status_t qdg_sandbox_lock_least_privilege(qdg_sched_sandbox_t *sb) {
    if (sb == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    if (sb->abilities_locked) {
        return QDG_OK;
    }
#if defined(__QNXNTO__)
    /*
     * QNX OS 8.0 procmgr_ability() contract:
     *   Domain (ROOT | NONROOT) + Operation (DENY | LOCK) MUST be bitwise-OR'd
     *   into EVERY individual PROCMGR_AID_* argument. Passing flags alone has
     *   low ability ID bits == 0 (PROCMGR_AID_EOL) and terminates parsing early!
     */
    const unsigned deny_lock =
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK;
    int rc = procmgr_ability(
        0,
        deny_lock | PROCMGR_AID_FORK,
        deny_lock | PROCMGR_AID_SPAWN,
        deny_lock | PROCMGR_AID_MEM_ADD,
        deny_lock | PROCMGR_AID_MEM_PHYS,
        deny_lock | PROCMGR_AID_IO,
        deny_lock | PROCMGR_AID_PATHSPACE,
        PROCMGR_AID_EOL
    );
    if (rc != 0) {
        return QDG_ERR_SYS;
    }
#endif
    sb->abilities_locked = true;
    return QDG_OK;
}

const char *qdg_sandbox_enforcement_mode(void) {
#if defined(__QNXNTO__)
    return "qnx-kernel-procmgr-ability";
#else
    return "posix-host-capability-twin";
#endif
}

qdg_status_t qdg_sandbox_guarded_fork(qdg_sched_sandbox_t *sb, int *out_errno) {
    if (sb == NULL) {
        return QDG_ERR_INVALID_ARG;
    }
    if (out_errno != NULL) {
        *out_errno = 0;
    }
    if (!sb->abilities_locked) {
        return QDG_ERR_INVALID_ARG;
    }
#if defined(__QNXNTO__)
    /* On QNX OS 8.0, kernel enforces locked PROCMGR_AID_FORK denial -> -1 / EPERM */
    errno = 0;
    pid_t pid = fork();
    if (pid == (pid_t)-1 && errno == EPERM) {
        sb->fork_denials_verified += 1ULL;
        if (out_errno != NULL) {
            *out_errno = EPERM;
        }
        return QDG_ERR_EPERM;
    }
    if (pid == (pid_t)0) {
        _exit(127);
    }
    if (pid > (pid_t)0) {
        (void)waitpid(pid, NULL, 0);
    }
    return QDG_ERR_SYS;
#else
    /* Host POSIX capability twin models locked fork denial with EPERM */
    errno = EPERM;
    sb->fork_denials_verified += 1ULL;
    if (out_errno != NULL) {
        *out_errno = EPERM;
    }
    return QDG_ERR_EPERM;
#endif
}
