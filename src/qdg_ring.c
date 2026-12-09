#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE 1
#endif
#include "qnx_detguard.h"
#include <string.h>

void qdg_ring_init(qdg_ring_t *ring) {
    if (ring == NULL) {
        return;
    }
    memset(ring->slots, 0, sizeof(ring->slots));
    atomic_init(&ring->head, 0U);
    atomic_init(&ring->tail, 0U);
    atomic_init(&ring->overflow_drops, 0ULL);
    atomic_init(&ring->total_pushed, 0ULL);
    atomic_init(&ring->total_popped, 0ULL);
}

qdg_status_t qdg_ring_push(qdg_ring_t *ring, const qdg_frame_t *frame) {
    if (ring == NULL || frame == NULL) {
        return QDG_ERR_INVALID_ARG;
    }

    const size_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    const size_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);

    if ((head - tail) >= QDG_RING_CAPACITY) {
        atomic_fetch_add_explicit(&ring->overflow_drops, 1ULL, memory_order_relaxed);
        return QDG_ERR_RING_FULL;
    }

    ring->slots[head & QDG_RING_MASK] = *frame;
    atomic_store_explicit(&ring->head, head + 1U, memory_order_release);
    atomic_fetch_add_explicit(&ring->total_pushed, 1ULL, memory_order_relaxed);
    return QDG_OK;
}

qdg_status_t qdg_ring_pop(qdg_ring_t *ring, qdg_frame_t *out_frame) {
    if (ring == NULL || out_frame == NULL) {
        return QDG_ERR_INVALID_ARG;
    }

    const size_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    const size_t head = atomic_load_explicit(&ring->head, memory_order_acquire);

    if (tail == head) {
        return QDG_ERR_RING_EMPTY;
    }

    *out_frame = ring->slots[tail & QDG_RING_MASK];
    atomic_store_explicit(&ring->tail, tail + 1U, memory_order_release);
    atomic_fetch_add_explicit(&ring->total_popped, 1ULL, memory_order_relaxed);
    return QDG_OK;
}

size_t qdg_ring_count(const qdg_ring_t *ring) {
    if (ring == NULL) {
        return 0U;
    }
    const size_t head = atomic_load_explicit(&ring->head, memory_order_acquire);
    const size_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
    return (head >= tail) ? (head - tail) : 0U;
}

uint64_t qdg_ring_drops(const qdg_ring_t *ring) {
    if (ring == NULL) {
        return 0ULL;
    }
    return atomic_load_explicit(&ring->overflow_drops, memory_order_relaxed);
}
