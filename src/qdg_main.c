#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "qnx_detguard.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BENCH_IPC_ROUNDS   4096U
#define BENCH_RING_FRAMES 50000U

/* Static zero-heap storage for benchmark worker state */
typedef struct qdg_bench_ctx {
    qdg_ipc_channel_t channel;
    qdg_ring_t        ring;
    qdg_watchdog_t    watchdog;
    uint32_t          rounds;
    uint64_t          latencies_ns[BENCH_IPC_ROUNDS];
    atomic_bool       server_ready;
    int               server_rc;
} qdg_bench_ctx_t;

static qdg_bench_ctx_t g_bench;

static void *server_worker(void *arg) {
    qdg_bench_ctx_t *ctx = (qdg_bench_ctx_t *)arg;
    atomic_store_explicit(&ctx->server_ready, true, memory_order_release);

    for (;;) {
        qdg_recv_kind_t kind = QDG_RECV_NONE;
        qdg_rcvid_t rcvid;
        qdg_frame_t req;
        qdg_pulse_t pulse;

        qdg_status_t st = qdg_ipc_receive(
            &ctx->channel, &kind, &rcvid, &req, &pulse, 2000000000ULL
        );
        if (st == QDG_ERR_CLOSED || st == QDG_ERR_TIMEOUT) {
            break;
        }
        if (st != QDG_OK) {
            continue;
        }
        if (kind == QDG_RECV_PULSE) {
            if (pulse.code == QDG_PULSE_SHUTDOWN) {
                break;
            }
            continue;
        }
        if (kind == QDG_RECV_MESSAGE) {
            uint64_t now = qdg_clock_now_ns();
            (void)qdg_watchdog_ingest_frame(&ctx->watchdog, &req, now);

            qdg_frame_t rep;
            uint64_t ack_val = req.seq_no;
            (void)qdg_frame_pack(&rep,
                                 (uint8_t)QDG_MSG_ACK,
                                 req.priority,
                                 0U,
                                 req.seq_no,
                                 now,
                                 &ack_val,
                                 sizeof(ack_val));
            (void)qdg_ipc_reply(&ctx->channel, rcvid, &rep);
        }
    }
    ctx->server_rc = 0;
    return NULL;
}

static void *ring_producer_worker(void *arg) {
    qdg_ring_t *ring = (qdg_ring_t *)arg;
    qdg_frame_t frame;
    for (uint64_t seq = 1ULL; seq <= BENCH_RING_FRAMES; ++seq) {
        (void)qdg_frame_pack(&frame,
                             (uint8_t)QDG_MSG_SENSOR_SAMPLE,
                             40U,
                             101U,
                             seq,
                             qdg_clock_now_ns(),
                             &seq,
                             sizeof(seq));
        while (qdg_ring_push(ring, &frame) == QDG_ERR_RING_FULL) {
            /* Busy-spin bounded backpressure in SPSC throughput test */
        }
    }
    return NULL;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

int main(int argc, char **argv) {
    bool json_mode = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0) {
            json_mode = true;
        }
    }

    memset(&g_bench, 0, sizeof(g_bench));
    g_bench.rounds = BENCH_IPC_ROUNDS;
    atomic_init(&g_bench.server_ready, false);

    qdg_ring_init(&g_bench.ring);
    uint64_t t0 = qdg_clock_now_ns();
    qdg_watchdog_init(&g_bench.watchdog, 3U, &g_bench.ring, t0);
    if (qdg_watchdog_register_task(&g_bench.watchdog,
                                   101U,
                                   "brake_actuator_ctrl",
                                   63U,
                                   50000000ULL, /* 50 ms host safety window */
                                   3U,
                                   t0) != QDG_OK) {
        fprintf(stderr, "Failed to register watchdog task\n");
        return 1;
    }

    if (qdg_ipc_channel_init(&g_bench.channel) != QDG_OK) {
        fprintf(stderr, "Failed to init IPC channel\n");
        return 1;
    }

    pthread_t srv_tid;
    if (pthread_create(&srv_tid, NULL, server_worker, &g_bench) != 0) {
        qdg_ipc_channel_destroy(&g_bench.channel);
        return 1;
    }
    while (!atomic_load_explicit(&g_bench.server_ready, memory_order_acquire)) {
        /* Wait for worker thread readiness */
    }

    /* 1. Measure synchronous MsgSend -> CRC32C -> Watchdog -> MsgReply RTT */
    for (uint32_t i = 0U; i < g_bench.rounds; ++i) {
        qdg_frame_t req;
        qdg_frame_t rep;
        uint64_t seq = (uint64_t)(i + 1U);
        uint64_t start_ns = qdg_clock_now_ns();
        (void)qdg_frame_pack(&req,
                             (uint8_t)QDG_MSG_ACTUATOR_CMD,
                             63U,
                             101U,
                             seq,
                             start_ns,
                             &seq,
                             sizeof(seq));
        qdg_status_t st = qdg_ipc_send(&g_bench.channel, &req, &rep, 1000000000ULL);
        uint64_t end_ns = qdg_clock_now_ns();
        if (st != QDG_OK) {
            fprintf(stderr, "IPC round %" PRIu32 " failed: %d\n", i, (int)st);
            qdg_ipc_channel_destroy(&g_bench.channel);
            (void)pthread_join(srv_tid, NULL);
            return 1;
        }
        g_bench.latencies_ns[i] = qdg_ns_delta(start_ns, end_ns);
        /* Drain ring periodically so black-box ring stays non-full */
        qdg_frame_t drained;
        (void)qdg_ring_pop(&g_bench.ring, &drained);
    }

    (void)qdg_ipc_send_pulse(&g_bench.channel, 63U, QDG_PULSE_SHUTDOWN, 0);
    (void)pthread_join(srv_tid, NULL);
    qdg_ipc_channel_destroy(&g_bench.channel);

    /* 2. Measure concurrent SPSC lock-free ring throughput + CRC-32C verification */
    qdg_ring_init(&g_bench.ring);
    pthread_t prod_tid;
    uint64_t ring_t0 = qdg_clock_now_ns();
    if (pthread_create(&prod_tid, NULL, ring_producer_worker, &g_bench.ring) != 0) {
        return 1;
    }
    uint64_t verified_frames = 0ULL;
    qdg_frame_t popped;
    while (verified_frames < BENCH_RING_FRAMES) {
        if (qdg_ring_pop(&g_bench.ring, &popped) == QDG_OK) {
            if (qdg_frame_verify(&popped) != QDG_OK ||
                popped.seq_no != (verified_frames + 1ULL)) {
                fprintf(stderr, "Ring verification mismatch at %" PRIu64 "\n", verified_frames);
                (void)pthread_join(prod_tid, NULL);
                return 1;
            }
            verified_frames += 1ULL;
        }
    }
    (void)pthread_join(prod_tid, NULL);
    uint64_t ring_elapsed_ns = qdg_ns_delta(ring_t0, qdg_clock_now_ns());

    qsort(g_bench.latencies_ns, g_bench.rounds, sizeof(uint64_t), cmp_u64);
    uint64_t p50_ns = g_bench.latencies_ns[g_bench.rounds / 2U];
    uint64_t p99_ns = g_bench.latencies_ns[(g_bench.rounds * 99U) / 100U];
    uint64_t max_ns = g_bench.latencies_ns[g_bench.rounds - 1U];

    uint32_t ietf_crc = qdg_crc32c_compute("123456789", 9U);

    if (json_mode) {
        printf("{\n");
        printf("  \"engine\": \"qnx_detguard_v2\",\n");
        printf("  \"execution_backend\": \"%s\",\n", qdg_backend_name());
        printf("  \"is_native_qnx_neutrino_target\": %s,\n",
#if defined(__QNXNTO__)
               "true"
#else
               "false"
#endif
        );
        printf("  \"runtime_heap_allocations\": 0,\n");
        printf("  \"frame_wire_bytes\": %u,\n", (unsigned)sizeof(qdg_frame_t));
        printf("  \"rfc3720_crc32c_check_hex\": \"0x%08" PRIX32 "\",\n", ietf_crc);
        printf("  \"ipc_rendezvous_rounds\": %" PRIu32 ",\n", g_bench.rounds);
        printf("  \"ipc_rtt_p50_ns\": %" PRIu64 ",\n", p50_ns);
        printf("  \"ipc_rtt_p99_ns\": %" PRIu64 ",\n", p99_ns);
        printf("  \"ipc_rtt_max_ns\": %" PRIu64 ",\n", max_ns);
        printf("  \"spsc_ring_verified_frames\": %" PRIu64 ",\n", verified_frames);
        printf("  \"spsc_ring_elapsed_ns\": %" PRIu64 ",\n", ring_elapsed_ns);
        printf("  \"watchdog_final_state\": \"%s\"\n",
               qdg_safety_state_str(g_bench.watchdog.state));
        printf("}\n");
    } else {
        printf("QNX-DeterministicGuard v2.0 (%s)\n", qdg_backend_name());
        printf("  RFC 3720 CRC-32C(\"123456789\") : 0x%08" PRIX32 "\n", ietf_crc);
        printf("  IPC Rendezvous (%u rounds)  : P50=%" PRIu64 " ns, P99=%" PRIu64 " ns, Max=%" PRIu64 " ns\n",
               g_bench.rounds, p50_ns, p99_ns, max_ns);
        printf("  Lock-Free SPSC Ring           : %" PRIu64 " CRC-verified frames in %" PRIu64 " ns\n",
               verified_frames, ring_elapsed_ns);
        printf("  Watchdog Final State          : %s\n",
               qdg_safety_state_str(g_bench.watchdog.state));
    }

    return 0;
}
