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
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_tests_run = 0;
static int g_tests_failed = 0;

#define EXPECT_TRUE(cond, msg)                                                      \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));     \
            g_tests_failed += 1;                                                    \
            return;                                                                 \
        }                                                                           \
    } while (0)

#define RUN_TEST(fn)                                                                \
    do {                                                                            \
        int before_fail = g_tests_failed;                                           \
        g_tests_run += 1;                                                           \
        fn();                                                                       \
        if (g_tests_failed == before_fail) {                                        \
            printf("  [PASS] %s\n", #fn);                                           \
        }                                                                           \
    } while (0)

/* 1. RFC 3720 Castagnoli CRC-32C Standard Vectors */
static void test_crc32c_rfc3720_vectors(void) {
    uint32_t c1 = qdg_crc32c_compute("123456789", 9U);
    EXPECT_TRUE(c1 == 0xE3069283U, "CRC-32C('123456789') must equal 0xE3069283");

    uint8_t zeros[32];
    memset(zeros, 0x00, sizeof(zeros));
    uint32_t c2 = qdg_crc32c_compute(zeros, sizeof(zeros));
    EXPECT_TRUE(c2 == 0x8A9136AAU, "CRC-32C(32x0x00) must equal 0x8A9136AA");

    uint8_t ones[32];
    memset(ones, 0xFF, sizeof(ones));
    uint32_t c3 = qdg_crc32c_compute(ones, sizeof(ones));
    EXPECT_TRUE(c3 == 0x62A8AB43U, "CRC-32C(32x0xFF) must equal 0x62A8AB43");

    uint8_t inc[32];
    for (size_t i = 0U; i < sizeof(inc); ++i) {
        inc[i] = (uint8_t)i;
    }
    uint32_t c4 = qdg_crc32c_compute(inc, sizeof(inc));
    EXPECT_TRUE(c4 == 0x46DD794EU, "CRC-32C(0x00..0x1F) must equal 0x46DD794E");
}

/* 2. Frame Packing & Single-Bit Tamper Rejection */
static void test_frame_pack_and_bitflip_rejection(void) {
    qdg_frame_t frame;
    const char payload[] = "AEB_BRAKE_TORQUE_NM=420";
    qdg_status_t st = qdg_frame_pack(&frame,
                                     (uint8_t)QDG_MSG_ACTUATOR_CMD,
                                     63U,
                                     7U,
                                     42ULL,
                                     123456789ULL,
                                     payload,
                                     sizeof(payload));
    EXPECT_TRUE(st == QDG_OK, "qdg_frame_pack should succeed");
    EXPECT_TRUE(frame.version == (uint8_t)QDG_FRAME_VERSION, "frame version must be 3");
    EXPECT_TRUE(qdg_frame_verify(&frame) == QDG_OK, "freshly packed frame must verify");

    uint8_t *raw = (uint8_t *)&frame;
    for (size_t byte_idx = 0U; byte_idx < sizeof(qdg_frame_t); ++byte_idx) {
        raw[byte_idx] ^= 0x01U;
        qdg_status_t bad_st = qdg_frame_verify(&frame);
        EXPECT_TRUE(bad_st == QDG_ERR_CRC_MISMATCH || bad_st == QDG_ERR_BAD_FRAME,
                    "single-bit flip must be rejected");
        raw[byte_idx] ^= 0x01U;
    }
    EXPECT_TRUE(qdg_frame_verify(&frame) == QDG_OK, "restored frame must verify again");
}

/* 3. Monotonic Wall Clock, Thread CPU-Time Clock & Deterministic Mock Override */
static uint64_t mock_clock_cb(void *ctx) {
    const uint64_t *val = (const uint64_t *)ctx;
    return *val;
}

static void test_monotonic_clock_and_thread_cputime(void) {
    uint64_t t1 = qdg_clock_now_ns();
    qdg_sleep_ns(1000000ULL); /* 1 ms */
    uint64_t t2 = qdg_clock_now_ns();
    EXPECT_TRUE(t2 > t1, "CLOCK_MONOTONIC must advance monotonically");
    EXPECT_TRUE(qdg_ns_delta(t2, t1) == 0ULL, "reverse delta must clamp to 0");

    uint64_t cpu1 = qdg_thread_cputime_ns();
    volatile uint64_t sink = 0ULL;
    for (uint64_t k = 0ULL; k < 50000ULL; ++k) {
        sink += k;
    }
    (void)sink;
    uint64_t cpu2 = qdg_thread_cputime_ns();
    EXPECT_TRUE(cpu2 >= cpu1, "CLOCK_THREAD_CPUTIME_ID must be non-decreasing");

    uint64_t fake_now = 99000000000ULL;
    qdg_clock_set_override(mock_clock_cb, &fake_now);
    EXPECT_TRUE(qdg_clock_now_ns() == 99000000000ULL, "mock clock override active");
    fake_now += 500000ULL;
    EXPECT_TRUE(qdg_clock_now_ns() == 99000500000ULL, "mock clock increments deterministically");
    qdg_clock_clear_override();
}

/* 4. Lock-Free SPSC Ring Wrap-Around, Drop Accounting & Multi-Thread Stress (Zero Busy-Spin) */
static qdg_ring_t g_test_ring;
#define MT_RING_COUNT 60000U

static void *mt_ring_producer(void *arg) {
    (void)arg;
    qdg_frame_t f;
    for (uint64_t i = 1ULL; i <= MT_RING_COUNT; ++i) {
        (void)qdg_frame_pack(&f, (uint8_t)QDG_MSG_SENSOR_SAMPLE, 30U, 5U, i, i * 1000ULL, &i, sizeof(i));
        while (qdg_ring_push(&g_test_ring, &f) == QDG_ERR_RING_FULL) {
            qdg_sleep_ns(1000ULL);
        }
    }
    return NULL;
}

static void test_lockfree_spsc_ring_wrap_and_concurrency(void) {
    qdg_ring_init(&g_test_ring);
    qdg_frame_t f;
    qdg_frame_t out;

    for (uint64_t i = 1ULL; i <= QDG_RING_CAPACITY; ++i) {
        (void)qdg_frame_pack(&f, (uint8_t)QDG_MSG_HEARTBEAT, 20U, 1U, i, i, NULL, 0U);
        EXPECT_TRUE(qdg_ring_push(&g_test_ring, &f) == QDG_OK, "push within capacity");
    }
    EXPECT_TRUE(qdg_ring_count(&g_test_ring) == QDG_RING_CAPACITY, "count == 256");

    EXPECT_TRUE(qdg_ring_push(&g_test_ring, &f) == QDG_ERR_RING_FULL, "257th push rejected");
    EXPECT_TRUE(qdg_ring_drops(&g_test_ring) == 1ULL, "overflow_drops == 1");

    for (uint64_t i = 1ULL; i <= 128ULL; ++i) {
        EXPECT_TRUE(qdg_ring_pop(&g_test_ring, &out) == QDG_OK, "pop first half");
        EXPECT_TRUE(out.seq_no == i, "FIFO order preserved");
    }
    for (uint64_t i = 257ULL; i <= 384ULL; ++i) {
        (void)qdg_frame_pack(&f, (uint8_t)QDG_MSG_HEARTBEAT, 20U, 1U, i, i, NULL, 0U);
        EXPECT_TRUE(qdg_ring_push(&g_test_ring, &f) == QDG_OK, "wrap-around push");
    }
    for (uint64_t i = 129ULL; i <= 384ULL; ++i) {
        EXPECT_TRUE(qdg_ring_pop(&g_test_ring, &out) == QDG_OK, "pop wrapped second half");
        EXPECT_TRUE(out.seq_no == i, "wrapped FIFO order preserved");
    }
    EXPECT_TRUE(qdg_ring_pop(&g_test_ring, &out) == QDG_ERR_RING_EMPTY, "empty ring returns EMPTY");

    qdg_ring_init(&g_test_ring);
    pthread_t prod;
    EXPECT_TRUE(pthread_create(&prod, NULL, mt_ring_producer, NULL) == 0, "spawn producer");
    uint64_t expected_seq = 1ULL;
    while (expected_seq <= MT_RING_COUNT) {
        if (qdg_ring_pop(&g_test_ring, &out) == QDG_OK) {
            EXPECT_TRUE(qdg_frame_verify(&out) == QDG_OK, "CRC valid across SPSC threads");
            EXPECT_TRUE(out.seq_no == expected_seq, "lossless strict sequence across threads");
            expected_seq += 1ULL;
        } else {
            qdg_sleep_ns(1000ULL);
        }
    }
    (void)pthread_join(prod, NULL);
}

/* 5. Watchdog Deterministic State Transitions (NOMINAL -> DEGRADED -> SAFE_HALT) */
static void test_watchdog_deterministic_automaton(void) {
    static qdg_ring_t bb_ring;
    static qdg_watchdog_t wd;
    qdg_ring_init(&bb_ring);

    uint64_t t = 1000000000ULL;
    qdg_watchdog_init(&wd, 2U, &bb_ring, t);
    EXPECT_TRUE(wd.state == QDG_STATE_INIT, "initial state INIT");

    EXPECT_TRUE(qdg_watchdog_register_task(&wd, 10U, "aeb_brake", 63U, 1000000ULL, 3U, t) == QDG_OK,
                "register task");
    EXPECT_TRUE(wd.state == QDG_STATE_NOMINAL, "transitions to NOMINAL upon registration");

    t += 500000ULL;
    qdg_frame_t hb;
    (void)qdg_frame_pack(&hb, (uint8_t)QDG_MSG_HEARTBEAT, 63U, 10U, 1ULL, t, NULL, 0U);
    EXPECT_TRUE(qdg_watchdog_ingest_frame(&wd, &hb, t) == QDG_OK, "valid heartbeat");
    EXPECT_TRUE(qdg_watchdog_poll(&wd, t) == QDG_STATE_NOMINAL, "still NOMINAL");

    EXPECT_TRUE(qdg_watchdog_ingest_frame(&wd, &hb, t + 1000ULL) == QDG_ERR_SEQ_REPLAY,
                "duplicate seq_no rejected");
    EXPECT_TRUE(wd.state == QDG_STATE_DEGRADED, "replay degrades state");

    t += 200000ULL;
    (void)qdg_frame_pack(&hb, (uint8_t)QDG_MSG_HEARTBEAT, 63U, 10U, 2ULL, t, NULL, 0U);
    EXPECT_TRUE(qdg_watchdog_ingest_frame(&wd, &hb, t) == QDG_OK, "fresh seq 2 recovers");
    EXPECT_TRUE(wd.state == QDG_STATE_NOMINAL, "recovered to NOMINAL");

    EXPECT_TRUE(qdg_watchdog_poll(&wd, t + 1500000ULL) == QDG_STATE_DEGRADED,
                "1 missed deadline enters DEGRADED");
    EXPECT_TRUE(qdg_watchdog_poll(&wd, t + 3200000ULL) == QDG_STATE_SAFE_HALT,
                "3 missed deadlines latches SAFE_HALT");

    t += 3300000ULL;
    (void)qdg_frame_pack(&hb, (uint8_t)QDG_MSG_HEARTBEAT, 63U, 10U, 3ULL, t, NULL, 0U);
    (void)qdg_watchdog_ingest_frame(&wd, &hb, t);
    EXPECT_TRUE(wd.state == QDG_STATE_SAFE_HALT, "SAFE_HALT remains latched");
    EXPECT_TRUE(qdg_ring_count(&bb_ring) >= 3U, "blackbox ring captured diagnostic events");
}

/* 6. IPC 64-Bit rcvid_t, Priority Pulses, Server-Side CRC EBADMSG & Timeout Unblock */
typedef struct ipc_test_bundle {
    qdg_ipc_channel_t ch;
    pthread_mutex_t   ready_mtx;
    pthread_cond_t    ready_cv;
    bool              ready;
} ipc_test_bundle_t;

static ipc_test_bundle_t g_ipc_test;

static void *ipc_test_server(void *arg) {
    ipc_test_bundle_t *b = (ipc_test_bundle_t *)arg;
    (void)pthread_mutex_lock(&b->ready_mtx);
    b->ready = true;
    (void)pthread_cond_signal(&b->ready_cv);
    (void)pthread_mutex_unlock(&b->ready_mtx);

    for (;;) {
        qdg_recv_kind_t kind = QDG_RECV_NONE;
        qdg_rcvid_t rcvid;
        qdg_frame_t msg;
        qdg_pulse_t pulse;
        qdg_status_t st = qdg_ipc_receive(&b->ch, &kind, &rcvid, &msg, &pulse, 500000000ULL);
        if (st == QDG_ERR_CLOSED || st == QDG_ERR_TIMEOUT) {
            break;
        }
        if (st != QDG_OK) {
            continue;
        }
        if (kind == QDG_RECV_PULSE && pulse.code == QDG_PULSE_SHUTDOWN) {
            break;
        }
        if (kind == QDG_RECV_MESSAGE) {
            if (msg.flags == 0xAAU) {
                qdg_sleep_ns(40000000ULL); /* 40 ms stall vs 8 ms client timeout */
            }
            qdg_frame_t rep;
            uint64_t echo = msg.seq_no * 10ULL;
            (void)qdg_frame_pack(&rep, (uint8_t)QDG_MSG_ACK, msg.priority, 0U, msg.seq_no,
                                 qdg_clock_now_ns(), &echo, sizeof(echo));
            (void)qdg_ipc_reply(&b->ch, rcvid, &rep);
        }
    }
    return NULL;
}

static void test_ipc_priority_pulses_crc_and_timeout_unblock(void) {
    memset(&g_ipc_test, 0, sizeof(g_ipc_test));
    EXPECT_TRUE(sizeof(qdg_native_rcvid_t) == 8U, "QNX OS 8.0 rcvid_t must be 64-bit");
    EXPECT_TRUE(pthread_mutex_init(&g_ipc_test.ready_mtx, NULL) == 0, "init ready mtx");
    EXPECT_TRUE(pthread_cond_init(&g_ipc_test.ready_cv, NULL) == 0, "init ready cv");
    EXPECT_TRUE(qdg_ipc_channel_init(&g_ipc_test.ch) == QDG_OK, "init IPC channel");

    EXPECT_TRUE(qdg_ipc_send_pulse(&g_ipc_test.ch, 10U, QDG_PULSE_HEARTBEAT, 100) == QDG_OK, "low pulse");
    EXPECT_TRUE(qdg_ipc_send_pulse(&g_ipc_test.ch, 63U, QDG_PULSE_WATCHDOG_TRIP, 999) == QDG_OK, "high pulse");
    EXPECT_TRUE(qdg_ipc_send_pulse(&g_ipc_test.ch, 25U, QDG_PULSE_HEARTBEAT, 250) == QDG_OK, "mid pulse");

    qdg_recv_kind_t kind;
    qdg_rcvid_t rcvid;
    qdg_frame_t msg;
    qdg_pulse_t pulse;

    EXPECT_TRUE(qdg_ipc_receive(&g_ipc_test.ch, &kind, &rcvid, &msg, &pulse, 50000000ULL) == QDG_OK, "recv 1");
    EXPECT_TRUE(kind == QDG_RECV_PULSE && pulse.priority == 63U && pulse.value == 999, "prio 63 first");

    EXPECT_TRUE(qdg_ipc_receive(&g_ipc_test.ch, &kind, &rcvid, &msg, &pulse, 50000000ULL) == QDG_OK, "recv 2");
    EXPECT_TRUE(kind == QDG_RECV_PULSE && pulse.priority == 25U && pulse.value == 250, "prio 25 second");

    EXPECT_TRUE(qdg_ipc_receive(&g_ipc_test.ch, &kind, &rcvid, &msg, &pulse, 50000000ULL) == QDG_OK, "recv 3");
    EXPECT_TRUE(kind == QDG_RECV_PULSE && pulse.priority == 10U && pulse.value == 100, "prio 10 third");

    pthread_t srv;
    EXPECT_TRUE(pthread_create(&srv, NULL, ipc_test_server, &g_ipc_test) == 0, "start server");
    (void)pthread_mutex_lock(&g_ipc_test.ready_mtx);
    while (!g_ipc_test.ready) {
        (void)pthread_cond_wait(&g_ipc_test.ready_cv, &g_ipc_test.ready_mtx);
    }
    (void)pthread_mutex_unlock(&g_ipc_test.ready_mtx);

    qdg_frame_t req;
    qdg_frame_t rep;
    (void)qdg_frame_pack(&req, (uint8_t)QDG_MSG_ACTUATOR_CMD, 50U, 3U, 7ULL, qdg_clock_now_ns(), NULL, 0U);
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &req, &rep, 200000000ULL) == QDG_OK, "valid MsgSend succeeds");
    uint64_t echoed = 0ULL;
    memcpy(&echoed, rep.payload, sizeof(echoed));
    EXPECT_TRUE(echoed == 70ULL, "server echoed deterministic payload");

    /* Corrupted CRC frame -> server rejects with EBADMSG and increments msg_crc_rejected */
    qdg_frame_t bad_req = req;
    bad_req.payload[0] ^= 0xFFU;
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &bad_req, &rep, 200000000ULL) == QDG_ERR_CRC_MISMATCH,
                "corrupted frame rejected server-side over IPC");
    EXPECT_TRUE(atomic_load_explicit(&g_ipc_test.ch.msg_crc_rejected, memory_order_relaxed) >= 1ULL,
                "server-side CRC rejection counter incremented");

    qdg_frame_t slow_req;
    (void)qdg_frame_pack(&slow_req, (uint8_t)QDG_MSG_ACTUATOR_CMD, 60U, 3U, 8ULL, qdg_clock_now_ns(), NULL, 0U);
    slow_req.flags = 0xAAU;
    slow_req.crc32c = qdg_crc32c_compute(&slow_req, offsetof(qdg_frame_t, crc32c));
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &slow_req, &rep, 8000000ULL) == QDG_ERR_TIMEOUT,
                "8ms client timeout unblocks cleanly from 40ms server stall");

    (void)qdg_frame_pack(&req, (uint8_t)QDG_MSG_ACTUATOR_CMD, 50U, 3U, 9ULL, qdg_clock_now_ns(), NULL, 0U);
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &req, &rep, 200000000ULL) == QDG_OK,
                "channel remains healthy after client timeout unblock");

    (void)qdg_ipc_send_pulse(&g_ipc_test.ch, 63U, QDG_PULSE_SHUTDOWN, 0);
    (void)pthread_join(srv, NULL);
    EXPECT_TRUE(atomic_load_explicit(&g_ipc_test.ch.client_unblocks, memory_order_relaxed) >= 1ULL,
                "unblock counter incremented");
    qdg_ipc_channel_destroy(&g_ipc_test.ch);
    (void)pthread_cond_destroy(&g_ipc_test.ready_cv);
    (void)pthread_mutex_destroy(&g_ipc_test.ready_mtx);
}

/* 7. QNX OS 8.0 SCHED_SPORADIC Budget Partitioning, Priority Demotion & Replenishment */
static void test_sporadic_budget_demotion_and_system_reserve(void) {
    qdg_sched_sandbox_t sb;
    uint64_t t = 10000000ULL;
    EXPECT_TRUE(qdg_sched_init(&sb, t) == QDG_OK, "init sporadic budgeter");
    EXPECT_TRUE(sb.system_reserve_pct == 100U, "System starts with 100% reserve");

    int16_t aeb_id = -1;
    int16_t hmi_id = -1;
    /* 55% + 30% = 85% allocated -> 15% System reserve (>= 10% floor) */
    EXPECT_TRUE(qdg_sporadic_register(&sb, "Safety_AEB", 63, 20,
                                      100000000ULL, 55000000ULL, 1, t, &aeb_id) == QDG_OK,
                "register Safety_AEB 55ms/100ms");
    EXPECT_TRUE(qdg_sporadic_register(&sb, "Cockpit_HMI", 30, 10,
                                      100000000ULL, 30000000ULL, 1, t, &hmi_id) == QDG_OK,
                "register Cockpit_HMI 30ms/100ms");
    EXPECT_TRUE(sb.system_reserve_pct == 15U, "15% reserved for procnto/System");

    /* Attempting +10% pushes System below 10% floor -> rejected */
    int16_t diag_id = -1;
    EXPECT_TRUE(qdg_sporadic_register(&sb, "Greedy_Diag", 25, 5,
                                      100000000ULL, 10000000ULL, 1, t, &diag_id) == QDG_ERR_CAPACITY,
                "rejects sporadic task starving System below 10%");

    pthread_attr_t attr;
    EXPECT_TRUE(qdg_sporadic_configure_pthread_attr(&sb, aeb_id, &attr) == QDG_OK,
                "configure pthread_attr for SCHED_SPORADIC");
    (void)pthread_attr_destroy(&attr);

    /* Slice 1: 40ms <= 55ms budget -> remains at normal priority 63 */
    bool throttled = true;
    EXPECT_TRUE(qdg_sporadic_account_slice(&sb, aeb_id, 40000000ULL, t + 40000000ULL, &throttled) == QDG_OK,
                "slice 1 accounted");
    EXPECT_TRUE(!throttled && sb.tasks[aeb_id].current_priority == 63,
                "40ms within 55ms budget stays at prio 63");

    /* Slice 2: +20ms => 60ms > 55ms budget -> demoted to low priority 20 */
    EXPECT_TRUE(qdg_sporadic_account_slice(&sb, aeb_id, 20000000ULL, t + 60000000ULL, &throttled) == QDG_OK,
                "slice 2 accounted");
    EXPECT_TRUE(throttled && sb.tasks[aeb_id].current_priority == 20 && sb.total_throttles == 1ULL,
                "60ms > 55ms triggers SCHED_SPORADIC demotion to low prio 20");

    /* Next replenishment period (t + 110ms) -> restores normal priority 63 */
    EXPECT_TRUE(qdg_sporadic_account_slice(&sb, aeb_id, 5000000ULL, t + 110000000ULL, &throttled) == QDG_OK,
                "next period slice accounted");
    EXPECT_TRUE(!throttled && sb.tasks[aeb_id].current_priority == 63,
                "replenishment restores normal priority 63");
}

/* 8. CLOCK_THREAD_CPUTIME_ID Overrun Watchdog Pulse + procmgr_ability() EPERM Fork Lock */
static void test_cpu_time_overrun_watchdog_and_sandbox_eperm(void) {
    static qdg_ipc_channel_t ch;
    EXPECT_TRUE(qdg_ipc_channel_init(&ch) == QDG_OK, "init notify channel");

    qdg_cpu_watchdog_t cw;
    EXPECT_TRUE(qdg_cpu_watchdog_arm(&cw, &ch, 0, 63U, 8000000ULL) == QDG_OK,
                "arm 8ms CLOCK_THREAD_CPUTIME_ID overrun watchdog");

    bool overrun = true;
    EXPECT_TRUE(qdg_cpu_watchdog_check(&cw, &ch, 0ULL, &overrun) == QDG_OK && !overrun,
                "within 8ms CPU budget does not trip");

    /* Simulate 9ms CPU execution overrun -> emits QDG_PULSE_CPU_OVERRUN */
    EXPECT_TRUE(qdg_cpu_watchdog_check(&cw, &ch, 9000000ULL, &overrun) == QDG_ERR_OVERRUN && overrun,
                "9ms CPU time trips overrun watchdog");

    qdg_recv_kind_t kind = QDG_RECV_NONE;
    qdg_rcvid_t rcvid;
    qdg_frame_t msg;
    qdg_pulse_t pulse;
    EXPECT_TRUE(qdg_ipc_receive(&ch, &kind, &rcvid, &msg, &pulse, 50000000ULL) == QDG_OK,
                "receive overrun pulse");
    EXPECT_TRUE(kind == QDG_RECV_PULSE && pulse.code == QDG_PULSE_CPU_OVERRUN,
                "overrun delivered QDG_PULSE_CPU_OVERRUN");

    qdg_cpu_watchdog_disarm(&cw);
    qdg_ipc_channel_destroy(&ch);

    /*
     * Run irreversible procmgr_ability() lockdown inside a dedicated child
     * process so the parent test runner retains PROCMGR_AID_FORK / PATHSPACE
     * for subsequent multi-process tests on real QNX OS 8.0.
     */
    pid_t sb_pid = fork();
    EXPECT_TRUE(sb_pid >= 0, "fork isolated sandbox verification child");
    if (sb_pid == 0) {
        qdg_sched_sandbox_t sb;
        if (qdg_sched_init(&sb, qdg_clock_now_ns()) != QDG_OK) {
            _exit(2);
        }
        if (qdg_sandbox_lock_least_privilege(&sb) != QDG_OK || !sb.abilities_locked) {
            _exit(3);
        }
        int ferr = 0;
        if (qdg_sandbox_guarded_fork(&sb, &ferr) != QDG_ERR_EPERM || ferr != EPERM) {
            _exit(4);
        }
        if (sb.fork_denials_verified != 1ULL) {
            _exit(5);
        }
        _exit(0);
    }

    int sb_status = 0;
    EXPECT_TRUE(waitpid(sb_pid, &sb_status, 0) == sb_pid &&
                WIFEXITED(sb_status) && WEXITSTATUS(sb_status) == 0,
                "isolated child locked procmgr_ability and denied fork() with EPERM");
}

/* 9. True 2-Process Client/Server Isolation & /dev/detguard Fault-Injection Suite */
static void test_resmgr_telemetry_and_two_process_ipc(void) {
    int ready_pipe[2];
    EXPECT_TRUE(pipe(ready_pipe) == 0, "create readiness pipe");

    pid_t srv_pid = fork();
    EXPECT_TRUE(srv_pid >= 0, "fork isolated server process");

    if (srv_pid == 0) {
        /* Child OS Process: Isolated /dev/detguard Resource Manager Server */
        (void)close(ready_pipe[0]);
        static qdg_resmgr_state_t srv_state;
        if (qdg_resmgr_state_init(&srv_state, false) != QDG_OK) {
            _exit(2);
        }
        uint16_t bound_port = 0U;
        qdg_status_t st = qdg_resmgr_serve(&srv_state, 0U, 12U, &bound_port, ready_pipe[1]);
        (void)close(ready_pipe[1]);
        qdg_resmgr_state_destroy(&srv_state);
        _exit((st == QDG_OK) ? 0 : 3);
    }

    /* Parent OS Process: Isolated Client Process */
    (void)close(ready_pipe[1]);
    uint16_t srv_port = 0U;
    ssize_t rn = read(ready_pipe[0], &srv_port, sizeof(srv_port));
    (void)close(ready_pipe[0]);
    EXPECT_TRUE(rn == (ssize_t)sizeof(srv_port), "server reported bound endpoint");

    qdg_proc_client_t cli;
    EXPECT_TRUE(qdg_proc_client_connect(&cli, srv_port) == QDG_OK, "client connected to server process");

    qdg_proc_req_t req;
    qdg_proc_rep_t rep;

    /* 1. Valid CRC frame -> NOMINAL */
    memset(&req, 0, sizeof(req));
    req.magic = QDG_FRAME_MAGIC;
    req.cmd = (uint32_t)QDG_CMD_FRAME;
    (void)qdg_frame_pack(&req.frame, (uint8_t)QDG_MSG_ACTUATOR_CMD, 63U, 101U, 1ULL,
                         qdg_clock_now_ns(), "BRAKE_OK", 8U);
    EXPECT_TRUE(qdg_proc_client_call(&cli, &req, &rep) == QDG_OK, "cross-process valid frame OK");
    EXPECT_TRUE(rep.safety_state == (uint32_t)QDG_STATE_NOMINAL, "state NOMINAL");

    /* 2. Corrupt CRC -> EBADMSG */
    req.frame.seq_no = 2ULL;
    req.frame.payload[0] ^= 0xFFU;
    EXPECT_TRUE(qdg_proc_client_call(&cli, &req, &rep) == QDG_ERR_CRC_MISMATCH &&
                rep.sys_errno == EBADMSG, "cross-process corrupt CRC -> EBADMSG");

    /* 3. Budget overrun -> SCHED_SPORADIC throttle + CPU watchdog overrun */
    memset(&req, 0, sizeof(req));
    req.magic = QDG_FRAME_MAGIC;
    req.cmd = (uint32_t)QDG_CMD_INJECT_BUDGET_OVERRUN;
    req.arg_u64 = 60000000ULL;
    EXPECT_TRUE(qdg_proc_client_call(&cli, &req, &rep) == QDG_ERR_OVERRUN,
                "cross-process budget overrun throttled");

    /* 4. Sandbox fork probe -> EPERM */
    memset(&req, 0, sizeof(req));
    req.magic = QDG_FRAME_MAGIC;
    req.cmd = (uint32_t)QDG_CMD_PROBE_SANDBOX_FORK;
    EXPECT_TRUE(qdg_proc_client_call(&cli, &req, &rep) == QDG_ERR_EPERM &&
                rep.sys_errno == EPERM, "server process sandbox denies fork() -> EPERM");

    /* 5. Deadline miss -> latching SAFE_HALT */
    memset(&req, 0, sizeof(req));
    req.magic = QDG_FRAME_MAGIC;
    req.cmd = (uint32_t)QDG_CMD_INJECT_DEADLINE_MISS;
    req.arg_u64 = 200000000ULL;
    (void)qdg_proc_client_call(&cli, &req, &rep);
    EXPECT_TRUE(rep.safety_state == (uint32_t)QDG_STATE_SAFE_HALT,
                "deadline miss latches SAFE_HALT across process boundary");
    EXPECT_TRUE(strstr(rep.text, "\"device\":\"/dev/detguard\"") != NULL &&
                strstr(rep.text, "\"safety_state\":\"SAFE_HALT\"") != NULL &&
                strstr(rep.text, "\"sandbox_locked\":true") != NULL,
                "/dev/detguard telemetry JSON reflects all fault injections");

    /* 6. Clean shutdown */
    memset(&req, 0, sizeof(req));
    req.magic = QDG_FRAME_MAGIC;
    req.cmd = (uint32_t)QDG_CMD_SHUTDOWN;
    EXPECT_TRUE(qdg_proc_client_call(&cli, &req, &rep) == QDG_OK, "clean shutdown accepted");
    qdg_proc_client_close(&cli);

    int wstatus = 0;
    EXPECT_TRUE(waitpid(srv_pid, &wstatus, 0) == srv_pid &&
                WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0,
                "isolated server process exited cleanly with status 0");
}

int main(int argc, char **argv) {
    int only_lab = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--lab") == 0 && (i + 1) < argc) {
            only_lab = atoi(argv[++i]);
        }
    }

    printf("Running QNX-DeterministicGuard v%s C11 Unit & Multi-Process Suite (%s)...\n",
           QDG_VERSION_STR, qdg_backend_name());

    if (only_lab == 1) {
        RUN_TEST(test_ipc_priority_pulses_crc_and_timeout_unblock);
    } else if (only_lab == 2) {
        RUN_TEST(test_sporadic_budget_demotion_and_system_reserve);
        RUN_TEST(test_monotonic_clock_and_thread_cputime);
    } else if (only_lab == 3) {
        RUN_TEST(test_cpu_time_overrun_watchdog_and_sandbox_eperm);
    } else if (only_lab == 4) {
        RUN_TEST(test_crc32c_rfc3720_vectors);
        RUN_TEST(test_frame_pack_and_bitflip_rejection);
        RUN_TEST(test_lockfree_spsc_ring_wrap_and_concurrency);
        RUN_TEST(test_watchdog_deterministic_automaton);
    } else if (only_lab == 5) {
        RUN_TEST(test_resmgr_telemetry_and_two_process_ipc);
    } else {
        RUN_TEST(test_crc32c_rfc3720_vectors);
        RUN_TEST(test_frame_pack_and_bitflip_rejection);
        RUN_TEST(test_monotonic_clock_and_thread_cputime);
        RUN_TEST(test_lockfree_spsc_ring_wrap_and_concurrency);
        RUN_TEST(test_watchdog_deterministic_automaton);
        RUN_TEST(test_ipc_priority_pulses_crc_and_timeout_unblock);
        RUN_TEST(test_sporadic_budget_demotion_and_system_reserve);
        RUN_TEST(test_cpu_time_overrun_watchdog_and_sandbox_eperm);
        RUN_TEST(test_resmgr_telemetry_and_two_process_ipc);
    }

    printf("Summary: %d/%d C11 test suites passed (%d failed).\n",
           g_tests_run - g_tests_failed, g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
