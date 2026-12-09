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
 * qdg_server.c — Standalone Process 1: QNX OS 8.0 /dev/detguard Resource Manager
 * & Named Microkernel Supervisor Server (0 heap allocations).
 *
 * Usage:
 *   ./build/qdg_server [--port <uint16>] [--max-reqs <uint32>]
 */

#include "qnx_detguard.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static qdg_resmgr_state_t g_server_state;

static uint32_t parse_u32(const char *s, uint32_t fallback) {
    if (s == NULL || s[0] == '\0') {
        return fallback;
    }
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || *end != '\0' || v > 0xFFFFFFFFUL) {
        return fallback;
    }
    return (uint32_t)v;
}

int main(int argc, char **argv) {
    uint16_t port = (uint16_t)QDG_DEFAULT_HOST_PORT;
    uint32_t max_reqs = 0U;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && (i + 1) < argc) {
            uint32_t p = parse_u32(argv[++i], QDG_DEFAULT_HOST_PORT);
            if (p <= 65535U) {
                port = (uint16_t)p;
            }
        } else if (strcmp(argv[i], "--max-reqs") == 0 && (i + 1) < argc) {
            max_reqs = parse_u32(argv[++i], 0U);
        }
    }

    /* Defer sandbox lock until qdg_resmgr_serve() binds /dev/detguard or socket */
    if (qdg_resmgr_state_init(&g_server_state, false) != QDG_OK) {
        fprintf(stderr, "qdg_server: failed to initialize supervisor state\n");
        return 1;
    }

    uint16_t bound_port = 0U;
    qdg_status_t st = qdg_resmgr_serve(&g_server_state, port, max_reqs, &bound_port, -1);

    char final_json[QDG_TELEMETRY_BUF_BYTES];
    (void)qdg_resmgr_format_telemetry_json(&g_server_state, final_json, sizeof(final_json));
    fputs(final_json, stdout);
    fflush(stdout);

    qdg_resmgr_state_destroy(&g_server_state);
    return (st == QDG_OK) ? 0 : 1;
}
