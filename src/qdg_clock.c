#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "qnx_detguard.h"
#include <time.h>

static qdg_clock_fn_t g_clock_override_fn = NULL;
static void *g_clock_override_ctx = NULL;

uint64_t qdg_clock_now_ns(void) {
    if (g_clock_override_fn != NULL) {
        return g_clock_override_fn(g_clock_override_ctx);
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;
}

uint64_t qdg_ns_delta(uint64_t start_ns, uint64_t end_ns) {
    if (end_ns >= start_ns) {
        return end_ns - start_ns;
    }
    return 0ULL;
}

void qdg_clock_set_override(qdg_clock_fn_t fn, void *ctx) {
    g_clock_override_fn = fn;
    g_clock_override_ctx = ctx;
}

void qdg_clock_clear_override(void) {
    g_clock_override_fn = NULL;
    g_clock_override_ctx = NULL;
}

const char *qdg_backend_name(void) {
#if defined(__QNXNTO__)
    return "qnx-neutrino-8.0-native";
#elif defined(__APPLE__)
    return "posix-host-fallback-darwin";
#elif defined(__linux__)
    return "posix-host-fallback-linux";
#else
    return "posix-host-fallback-generic";
#endif
}
