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
 * qdg_client.c — Standalone Process 2: Isolated Client & Fault-Injection Driver
 * connecting to qdg_server across OS process boundaries (name_open on QNX OS 8.0;
 * 127.0.0.1 loopback IPC on POSIX hosts). Zero heap allocations.
 *
 * Usage:
 *   ./build/qdg_client [--port <uint16>] [--telemetry | --fault-demo | --shutdown]
 */

#include "qnx_detguard.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t parse_port(const char *s) {
    if (s == NULL || s[0] == '\0') {
        return (uint16_t)QDG_DEFAULT_HOST_PORT;
    }
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || *end != '\0' || v == 0UL || v > 65535UL) {
        return (uint16_t)QDG_DEFAULT_HOST_PORT;
    }
    return (uint16_t)v;
}

static qdg_status_t connect_with_retry(qdg_proc_client_t *cli, uint16_t port) {
    for (int attempt = 0; attempt < 40; ++attempt) {
        if (qdg_proc_client_connect(cli, port) == QDG_OK) {
            return QDG_OK;
        }
        qdg_sleep_ns(25000000ULL); /* 25 ms bounded backoff */
    }
    return QDG_ERR_TIMEOUT;
}

int main(int argc, char **argv) {
    uint16_t port = (uint16_t)QDG_DEFAULT_HOST_PORT;
    bool fault_demo = false;
    bool telemetry_only = false;
    bool shutdown_after = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && (i + 1) < argc) {
            port = parse_port(argv[++i]);
        } else if (strcmp(argv[i], "--fault-demo") == 0) {
            fault_demo = true;
        } else if (strcmp(argv[i], "--telemetry") == 0) {
            telemetry_only = true;
        } else if (strcmp(argv[i], "--shutdown") == 0) {
            shutdown_after = true;
        }
    }

    if (!fault_demo && !telemetry_only && !shutdown_after) {
        fault_demo = true;
    }

    qdg_proc_client_t cli;
    if (connect_with_retry(&cli, port) != QDG_OK) {
        fprintf(stderr, "qdg_client: failed to connect to server on port %u\n", (unsigned)port);
        return 1;
    }

    qdg_proc_req_t req;
    qdg_proc_rep_t rep;
    int exit_rc = 0;

    if (telemetry_only) {
        memset(&req, 0, sizeof(req));
        req.magic = QDG_FRAME_MAGIC;
        req.cmd = (uint32_t)QDG_CMD_TELEMETRY;
        if (qdg_proc_client_call(&cli, &req, &rep) != QDG_OK) {
            exit_rc = 1;
        } else {
            fputs(rep.text, stdout);
        }
    }

    if (fault_demo) {
        bool step1_ok = false;
        bool step2_crc_ebadmsg = false;
        bool step3_budget_overrun = false;
        bool step4_fork_eperm = false;
        bool step5_deadline_safe_halt = false;

        /* Step 1: Nominal CRC-32C heartbeat frame */
        memset(&req, 0, sizeof(req));
        req.magic = QDG_FRAME_MAGIC;
        req.cmd = (uint32_t)QDG_CMD_FRAME;
        const char msg[] = "AEB_NOMINAL_OK";
        (void)qdg_frame_pack(&req.frame, (uint8_t)QDG_MSG_ACTUATOR_CMD, 63U, 101U, 1ULL,
                             qdg_clock_now_ns(), msg, sizeof(msg));
        if (qdg_proc_client_call(&cli, &req, &rep) == QDG_OK &&
            rep.safety_state == (uint32_t)QDG_STATE_NOMINAL) {
            step1_ok = true;
        }

        /* Step 2: Corrupt CRC bitflip -> server rejects with EBADMSG */
        req.frame.seq_no = 2ULL;
        req.frame.payload[0] ^= 0xFFU;
        qdg_status_t crc_st = qdg_proc_client_call(&cli, &req, &rep);
        if (crc_st == QDG_ERR_CRC_MISMATCH && rep.sys_errno == EBADMSG) {
            step2_crc_ebadmsg = true;
        }

        /* Step 3: Inject SCHED_SPORADIC + CLOCK_THREAD_CPUTIME_ID budget overrun */
        memset(&req, 0, sizeof(req));
        req.magic = QDG_FRAME_MAGIC;
        req.cmd = (uint32_t)QDG_CMD_INJECT_BUDGET_OVERRUN;
        req.arg_u64 = 60000000ULL; /* 60 ms > 50 ms budget */
        if (qdg_proc_client_call(&cli, &req, &rep) == QDG_ERR_OVERRUN) {
            step3_budget_overrun = true;
        }

        /* Step 4: Verify procmgr_ability() least-privilege fork() denial -> EPERM */
        memset(&req, 0, sizeof(req));
        req.magic = QDG_FRAME_MAGIC;
        req.cmd = (uint32_t)QDG_CMD_PROBE_SANDBOX_FORK;
        if (qdg_proc_client_call(&cli, &req, &rep) == QDG_ERR_EPERM &&
            rep.sys_errno == EPERM) {
            step4_fork_eperm = true;
        }

        /* Step 5: Inject watchdog deadline miss -> latching SAFE_HALT */
        memset(&req, 0, sizeof(req));
        req.magic = QDG_FRAME_MAGIC;
        req.cmd = (uint32_t)QDG_CMD_INJECT_DEADLINE_MISS;
        req.arg_u64 = 200000000ULL; /* 200 ms >= 3 * 50 ms deadline */
        (void)qdg_proc_client_call(&cli, &req, &rep);
        if (rep.safety_state == (uint32_t)QDG_STATE_SAFE_HALT) {
            step5_deadline_safe_halt = true;
        }

        /* Step 6: Fetch live /dev/detguard telemetry JSON */
        memset(&req, 0, sizeof(req));
        req.magic = QDG_FRAME_MAGIC;
        req.cmd = (uint32_t)QDG_CMD_TELEMETRY;
        (void)qdg_proc_client_call(&cli, &req, &rep);

        bool all_ok = step1_ok && step2_crc_ebadmsg && step3_budget_overrun &&
                      step4_fork_eperm && step5_deadline_safe_halt;
        printf("{\n");
        printf("  \"mode\": \"two_process_fault_injection\",\n");
        printf("  \"step1_nominal_frame_ok\": %s,\n", step1_ok ? "true" : "false");
        printf("  \"step2_corrupt_crc_ebadmsg\": %s,\n", step2_crc_ebadmsg ? "true" : "false");
        printf("  \"step3_sporadic_budget_overrun\": %s,\n", step3_budget_overrun ? "true" : "false");
        printf("  \"step4_sandbox_fork_eperm\": %s,\n", step4_fork_eperm ? "true" : "false");
        printf("  \"step5_deadline_miss_safe_halt\": %s,\n", step5_deadline_safe_halt ? "true" : "false");
        printf("  \"all_fault_checks_passed\": %s,\n", all_ok ? "true" : "false");
        /* Strip trailing newline from rep.text when embedding as JSON object */
        size_t tlen = strlen(rep.text);
        while (tlen > 0U && (rep.text[tlen - 1U] == '\n' || rep.text[tlen - 1U] == '\r')) {
            rep.text[--tlen] = '\0';
        }
        printf("  \"dev_detguard_telemetry\": %s\n", (tlen > 0U) ? rep.text : "{}");
        printf("}\n");

        if (!all_ok) {
            exit_rc = 1;
        }
        shutdown_after = true;
    }

    if (shutdown_after) {
        memset(&req, 0, sizeof(req));
        req.magic = QDG_FRAME_MAGIC;
        req.cmd = (uint32_t)QDG_CMD_SHUTDOWN;
        (void)qdg_proc_client_call(&cli, &req, &rep);
    }

    qdg_proc_client_close(&cli);
    return exit_rc;
}
