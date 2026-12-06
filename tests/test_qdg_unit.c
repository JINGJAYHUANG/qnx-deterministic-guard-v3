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
#include <string.h>
#include <time.h>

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
    /* Vector A: ASCII "123456789" -> 0xE3069283 */
    uint32_t c1 = qdg_crc32c_compute("123456789", 9U);
    EXPECT_TRUE(c1 == 0xE3069283U, "CRC-32C('123456789') must equal 0xE3069283");

    /* Vector B: 32 bytes of 0x00 -> 0x8A9136AA */
    uint8_t zeros[32];
    memset(zeros, 0x00, sizeof(zeros));
    uint32_t c2 = qdg_crc32c_compute(zeros, sizeof(zeros));
    EXPECT_TRUE(c2 == 0x8A9136AAU, "CRC-32C(32x0x00) must equal 0x8A9136AA");

    /* Vector C: 32 bytes of 0xFF -> 0x62A8AB43 */
    uint8_t ones[32];
    memset(ones, 0xFF, sizeof(ones));
    uint32_t c3 = qdg_crc32c_compute(ones, sizeof(ones));
    EXPECT_TRUE(c3 == 0x62A8AB43U, "CRC-32C(32x0xFF) must equal 0x62A8AB43");

    /* Vector D: Incremental 0x00..0x1F -> 0x46DD794E */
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
    EXPECT_TRUE(qdg_frame_verify(&frame) == QDG_OK, "freshly packed frame must verify");

    /* Flip every byte position across header + payload and assert rejection */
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

/* 3. Monotonic Clock & Deterministic Mock Override */
static uint64_t mock_clock_cb(void *ctx) {
    const uint64_t *val = (const uint64_t *)ctx;
    return *val;
}

static void test_monotonic_clock_and_mock_override(void) {
    uint64_t t1 = qdg_clock_now_ns();
    struct timespec nap = {0, 1000000L}; /* 1 ms */
    (void)nanosleep(&nap, NULL);
    uint64_t t2 = qdg_clock_now_ns();
    EXPECT_TRUE(t2 > t1, "CLOCK_MONOTONIC must advance monotonically");
    EXPECT_TRUE(qdg_ns_delta(t2, t1) == 0ULL, "reverse delta must clamp to 0");

    uint64_t fake_now = 99000000000ULL;
    qdg_clock_set_override(mock_clock_cb, &fake_now);
    EXPECT_TRUE(qdg_clock_now_ns() == 99000000000ULL, "mock clock override active");
    fake_now += 500000ULL;
    EXPECT_TRUE(qdg_clock_now_ns() == 99000500000ULL, "mock clock increments deterministically");
    qdg_clock_clear_override();
}

/* 4. Lock-Free SPSC Ring Wrap-Around, Full Drop Accounting & Multi-Thread Stress */
static qdg_ring_t g_test_ring;
#define MT_RING_COUNT 60000U

static void *mt_ring_producer(void *arg) {
    (void)arg;
    qdg_frame_t f;
    for (uint64_t i = 1ULL; i <= MT_RING_COUNT; ++i) {
        (void)qdg_frame_pack(&f, (uint8_t)QDG_MSG_SENSOR_SAMPLE, 30U, 5U, i, i * 1000ULL, &i, sizeof(i));
        while (qdg_ring_push(&g_test_ring, &f) == QDG_ERR_RING_FULL) {
            /* spin */
        }
    }
    return NULL;
}

static void test_lockfree_spsc_ring_wrap_and_concurrency(void) {
    qdg_ring_init(&g_test_ring);
    qdg_frame_t f;
    qdg_frame_t out;

    /* Fill to exact capacity (256) */
    for (uint64_t i = 1ULL; i <= QDG_RING_CAPACITY; ++i) {
        (void)qdg_frame_pack(&f, (uint8_t)QDG_MSG_HEARTBEAT, 20U, 1U, i, i, NULL, 0U);
        EXPECT_TRUE(qdg_ring_push(&g_test_ring, &f) == QDG_OK, "push within capacity");
    }
    EXPECT_TRUE(qdg_ring_count(&g_test_ring) == QDG_RING_CAPACITY, "count == 256");

    /* 257th push must return QDG_ERR_RING_FULL and increment overflow_drops */
    EXPECT_TRUE(qdg_ring_push(&g_test_ring, &f) == QDG_ERR_RING_FULL, "257th push rejected");
    EXPECT_TRUE(qdg_ring_drops(&g_test_ring) == 1ULL, "overflow_drops == 1");

    /* Drain half, push another half to force index wrap-around across QDG_RING_MASK */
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

    /* Multi-threaded 60,000-frame producer/consumer stress */
    qdg_ring_init(&g_test_ring);
    pthread_t prod;
    EXPECT_TRUE(pthread_create(&prod, NULL, mt_ring_producer, NULL) == 0, "spawn producer");
    uint64_t expected_seq = 1ULL;
    while (expected_seq <= MT_RING_COUNT) {
        if (qdg_ring_pop(&g_test_ring, &out) == QDG_OK) {
            EXPECT_TRUE(qdg_frame_verify(&out) == QDG_OK, "CRC valid across SPSC threads");
            EXPECT_TRUE(out.seq_no == expected_seq, "lossless strict sequence across threads");
            expected_seq += 1ULL;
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

    /* Register brake task with 1,000,000 ns (1 ms) deadline, max 3 misses */
    EXPECT_TRUE(qdg_watchdog_register_task(&wd, 10U, "aeb_brake", 63U, 1000000ULL, 3U, t) == QDG_OK,
                "register task");
    EXPECT_TRUE(wd.state == QDG_STATE_NOMINAL, "transitions to NOMINAL upon registration");

    /* Valid heartbeat at t + 500 us */
    t += 500000ULL;
    qdg_frame_t hb;
    (void)qdg_frame_pack(&hb, (uint8_t)QDG_MSG_HEARTBEAT, 63U, 10U, 1ULL, t, NULL, 0U);
    EXPECT_TRUE(qdg_watchdog_ingest_frame(&wd, &hb, t) == QDG_OK, "valid heartbeat");
    EXPECT_TRUE(qdg_watchdog_poll(&wd, t) == QDG_STATE_NOMINAL, "still NOMINAL");

    /* Replay same sequence 1 -> rejected & transitions to DEGRADED */
    EXPECT_TRUE(qdg_watchdog_ingest_frame(&wd, &hb, t + 1000ULL) == QDG_ERR_SEQ_REPLAY,
                "duplicate seq_no rejected");
    EXPECT_TRUE(wd.state == QDG_STATE_DEGRADED, "replay degrades state");

    /* Fresh valid sequence 2 -> recovers to NOMINAL because crc_faults == 0 & misses == 0 */
    t += 200000ULL;
    (void)qdg_frame_pack(&hb, (uint8_t)QDG_MSG_HEARTBEAT, 63U, 10U, 2ULL, t, NULL, 0U);
    EXPECT_TRUE(qdg_watchdog_ingest_frame(&wd, &hb, t) == QDG_OK, "fresh seq 2 recovers");
    EXPECT_TRUE(wd.state == QDG_STATE_NOMINAL, "recovered to NOMINAL");

    /* Advance 1.5 ms (> 1 ms deadline, 1 miss < 3) -> DEGRADED */
    EXPECT_TRUE(qdg_watchdog_poll(&wd, t + 1500000ULL) == QDG_STATE_DEGRADED,
                "1 missed deadline enters DEGRADED");

    /* Advance 3.2 ms (>= 3 misses) -> latching SAFE_HALT */
    EXPECT_TRUE(qdg_watchdog_poll(&wd, t + 3200000ULL) == QDG_STATE_SAFE_HALT,
                "3 missed deadlines latches SAFE_HALT");

    /* Subsequent valid frame MUST NOT unlatch SAFE_HALT */
    t += 3300000ULL;
    (void)qdg_frame_pack(&hb, (uint8_t)QDG_MSG_HEARTBEAT, 63U, 10U, 3ULL, t, NULL, 0U);
    (void)qdg_watchdog_ingest_frame(&wd, &hb, t);
    EXPECT_TRUE(wd.state == QDG_STATE_SAFE_HALT, "SAFE_HALT remains latched");
    EXPECT_TRUE(qdg_ring_count(&bb_ring) >= 3U, "blackbox ring captured diagnostic events");
}

/* 6. IPC Priority Pulses, Synchronous Rendezvous, CRC Rejection & Client Timeout Unblock */
typedef struct ipc_test_bundle {
    qdg_ipc_channel_t ch;
    atomic_bool       ready;
    bool              stall_next_msg;
} ipc_test_bundle_t;

static ipc_test_bundle_t g_ipc_test;

static void *ipc_test_server(void *arg) {
    ipc_test_bundle_t *b = (ipc_test_bundle_t *)arg;
    atomic_store_explicit(&b->ready, true, memory_order_release);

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
            /* e.g. QDG_ERR_CRC_MISMATCH already replied EBADMSG to client */
            continue;
        }
        if (kind == QDG_RECV_PULSE && pulse.code == QDG_PULSE_SHUTDOWN) {
            break;
        }
        if (kind == QDG_RECV_MESSAGE) {
            if (msg.flags == 0xAAU) {
                /* Deliberately stall longer than client's timeout to trigger UNBLOCK */
                struct timespec hold = {0, 40000000L}; /* 40 ms */
                (void)nanosleep(&hold, NULL);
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
    EXPECT_TRUE(qdg_ipc_channel_init(&g_ipc_test.ch) == QDG_OK, "init IPC channel");

    /* Verify pulse priority ordering before starting server thread */
    EXPECT_TRUE(qdg_ipc_send_pulse(&g_ipc_test.ch, 10U, QDG_PULSE_HEARTBEAT, 100) == QDG_OK, "low pulse");
    EXPECT_TRUE(qdg_ipc_send_pulse(&g_ipc_test.ch, 63U, QDG_PULSE_WATCHDOG_TRIP, 999) == QDG_OK, "high pulse");
    EXPECT_TRUE(qdg_ipc_send_pulse(&g_ipc_test.ch, 25U, QDG_PULSE_HEARTBEAT, 250) == QDG_OK, "mid pulse");

    qdg_recv_kind_t kind;
    qdg_rcvid_t rcvid;
    qdg_frame_t msg;
    qdg_pulse_t pulse;

    EXPECT_TRUE(qdg_ipc_receive(&g_ipc_test.ch, &kind, &rcvid, &msg, &pulse, 50000000ULL) == QDG_OK, "recv 1");
    EXPECT_TRUE(kind == QDG_RECV_PULSE && pulse.priority == 63U && pulse.value == 999, "prio 63 delivered first");

    EXPECT_TRUE(qdg_ipc_receive(&g_ipc_test.ch, &kind, &rcvid, &msg, &pulse, 50000000ULL) == QDG_OK, "recv 2");
    EXPECT_TRUE(kind == QDG_RECV_PULSE && pulse.priority == 25U && pulse.value == 250, "prio 25 delivered second");

    EXPECT_TRUE(qdg_ipc_receive(&g_ipc_test.ch, &kind, &rcvid, &msg, &pulse, 50000000ULL) == QDG_OK, "recv 3");
    EXPECT_TRUE(kind == QDG_RECV_PULSE && pulse.priority == 10U && pulse.value == 100, "prio 10 delivered third");

    /* Launch server thread for synchronous rendezvous tests */
    atomic_init(&g_ipc_test.ready, false);
    pthread_t srv;
    EXPECT_TRUE(pthread_create(&srv, NULL, ipc_test_server, &g_ipc_test) == 0, "start server");
    while (!atomic_load_explicit(&g_ipc_test.ready, memory_order_acquire)) {
        /* wait */
    }

    /* Valid MsgSend -> MsgReply */
    qdg_frame_t req;
    qdg_frame_t rep;
    (void)qdg_frame_pack(&req, (uint8_t)QDG_MSG_ACTUATOR_CMD, 50U, 3U, 7ULL, qdg_clock_now_ns(), NULL, 0U);
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &req, &rep, 200000000ULL) == QDG_OK, "valid MsgSend succeeds");
    uint64_t echoed = 0ULL;
    memcpy(&echoed, rep.payload, sizeof(echoed));
    EXPECT_TRUE(echoed == 70ULL, "server echoed deterministic payload");

    /* Corrupted CRC frame -> server rejects with EBADMSG -> QDG_ERR_CRC_MISMATCH */
    qdg_frame_t bad_req = req;
    bad_req.payload[0] ^= 0xFFU;
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &bad_req, &rep, 200000000ULL) == QDG_ERR_CRC_MISMATCH,
                "corrupted frame rejected over IPC");

    /* Client timeout while server holds rcvid -> triggers UNBLOCK pulse without deadlock */
    qdg_frame_t slow_req;
    (void)qdg_frame_pack(&slow_req, (uint8_t)QDG_MSG_ACTUATOR_CMD, 60U, 3U, 8ULL, qdg_clock_now_ns(), NULL, 0U);
    slow_req.flags = 0xAAU;
    slow_req.crc32c = qdg_crc32c_compute(&slow_req, offsetof(qdg_frame_t, crc32c));
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &slow_req, &rep, 8000000ULL) == QDG_ERR_TIMEOUT,
                "8ms client timeout unblocks cleanly from 40ms server stall");

    /* Subsequent request still works after timeout unblock */
    (void)qdg_frame_pack(&req, (uint8_t)QDG_MSG_ACTUATOR_CMD, 50U, 3U, 9ULL, qdg_clock_now_ns(), NULL, 0U);
    EXPECT_TRUE(qdg_ipc_send(&g_ipc_test.ch, &req, &rep, 200000000ULL) == QDG_OK,
                "channel remains healthy after client timeout unblock");

    (void)qdg_ipc_send_pulse(&g_ipc_test.ch, 63U, QDG_PULSE_SHUTDOWN, 0);
    (void)pthread_join(srv, NULL);
    EXPECT_TRUE(atomic_load_explicit(&g_ipc_test.ch.client_unblocks, memory_order_relaxed) >= 1ULL,
                "unblock counter incremented");
    qdg_ipc_channel_destroy(&g_ipc_test.ch);
}

static void test_aps_partition_budget_and_bankruptcy(void) {
    qdg_aps_scheduler_t aps;
    EXPECT_TRUE(qdg_aps_init(&aps, 100U, 1000000ULL) == QDG_OK, "100ms APS window init");
    EXPECT_TRUE(aps.system_remaining_pct == 100U, "System starts at 100%");

    int16_t safety_id = -1;
    int16_t hmi_id = -1;
    EXPECT_TRUE(qdg_aps_create_partition(&aps, "Safety_AEB", 55U, 8U, &safety_id) == QDG_OK, "create Safety_AEB 55%");
    EXPECT_TRUE(qdg_aps_create_partition(&aps, "Cockpit_HMI", 30U, 0U, &hmi_id) == QDG_OK, "create Cockpit_HMI 30%");
    EXPECT_TRUE(aps.system_remaining_pct == 15U, "15% left for System");

    /* Attempting to allocate another 10% would push System below 10% minimum -> must fail! */
    int16_t diag_id = -1;
    EXPECT_TRUE(qdg_aps_create_partition(&aps, "Greedy_Diag", 10U, 0U, &diag_id) == QDG_ERR_CAPACITY,
                "rejects partition starving System below 10%");

    /* Account 5ms critical slice (< 8ms budget) -> not bankrupt */
    bool bankrupt = true;
    EXPECT_TRUE(qdg_aps_account_slice(&aps, safety_id, 5000000ULL, true, 1005000ULL, &bankrupt) == QDG_OK, "slice 1");
    EXPECT_TRUE(!bankrupt, "5ms within 8ms critical budget");

    /* Account another 4ms critical slice inside same 100ms window (9ms > 8ms) -> bankrupt latched! */
    EXPECT_TRUE(qdg_aps_account_slice(&aps, safety_id, 4000000ULL, true, 1009000ULL, &bankrupt) == QDG_OK, "slice 2");
    EXPECT_TRUE(bankrupt, "9ms > 8ms triggers deterministic APS bankruptcy latch");

    EXPECT_TRUE(qdg_sandbox_lock_least_privilege(&aps) == QDG_OK && aps.abilities_locked,
                "procmgr_ability least-privilege lock succeeds");
}

int main(void) {
    printf("Running QNX-DeterministicGuard C11 Unit & Concurrency Suite (%s)...\n",
           qdg_backend_name());
    RUN_TEST(test_crc32c_rfc3720_vectors);
    RUN_TEST(test_frame_pack_and_bitflip_rejection);
    RUN_TEST(test_monotonic_clock_and_mock_override);
    RUN_TEST(test_lockfree_spsc_ring_wrap_and_concurrency);
    RUN_TEST(test_watchdog_deterministic_automaton);
    RUN_TEST(test_ipc_priority_pulses_crc_and_timeout_unblock);
    RUN_TEST(test_aps_partition_budget_and_bankruptcy);

    printf("Summary: %d/%d C11 test suites passed (%d failed).\n",
           g_tests_run - g_tests_failed, g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
