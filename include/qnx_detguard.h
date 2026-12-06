#ifndef QNX_DETGUARD_H
#define QNX_DETGUARD_H

/*
 * QNX-DeterministicGuard (qnx_detguard v2.0)
 * Zero-Allocation Deterministic C11 / POSIX Real-Time Safety-Critical
 * Microkernel IPC, CRC-32C Frame Verifier, Lock-Free SPSC Telemetry Ring,
 * and Fault-Tolerant Watchdog Engine for QNX SDP 8.0 (Neutrino) & POSIX Hosts.
 *
 * Design Guarantees:
 *   1. Zero dynamic heap allocation (no malloc/calloc/realloc/free) across all
 *      runtime primitives; all state is caller-allocated and statically bounded.
 *   2. Monotonic nanosecond timing via POSIX clock_gettime(CLOCK_MONOTONIC)
 *      with deterministic mock clock injection for cycle-exact unit testing.
 *   3. Castagnoli CRC-32C (0x1EDC6F41 / reflected 0x82F63B78) deterministic
 *      64-byte wire frame authentication (RFC 3720 verified).
 *   4. Cache-line isolated (_Alignas(64)) C11 atomic acquire/release SPSC ring.
 *   5. Native QNX Neutrino 8.0 MsgSend/MsgReceive/MsgReply/MsgError/MsgSendPulse
 *      compiled under __QNXNTO__ (with priority inheritance preserved by omitting
 *      _NTO_CHF_FIXED_PRIORITY, plus _NTO_CHF_UNBLOCK handling), paired with a
 *      portable POSIX synchronous rendezvous + priority pulse fallback for
 *      macOS/Linux host verification and CI.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__QNXNTO__)
#include <sys/neutrino.h>
#include <sys/netmgr.h>
#include <sys/syspage.h>
#include <sys/sched_aps.h>
#include <sys/procmgr.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Constants & Error Codes
 * ------------------------------------------------------------------------- */
#define QDG_FRAME_MAGIC         0x514E5838U /* ASCII "QNX8" */
#define QDG_FRAME_VERSION       2U
#define QDG_FRAME_PAYLOAD_BYTES 28U
#define QDG_FRAME_WIRE_BYTES    64U

#define QDG_RING_CAPACITY       256U /* Must be power of 2; 256 * 64B = 16 KiB */
#define QDG_RING_MASK           (QDG_RING_CAPACITY - 1U)

#define QDG_MAX_SUPERVISED_TASKS 16U
#define QDG_TASK_NAME_MAX        24U
#define QDG_POSIX_PULSE_CAP      64U
#define QDG_POSIX_SLOT_CAP       16U

/* Pulse codes compatible with QNX _PULSE_CODE_MINAVAIL.._PULSE_CODE_MAXAVAIL */
#define QDG_PULSE_HEARTBEAT      16
#define QDG_PULSE_WATCHDOG_TRIP  17
#define QDG_PULSE_SHUTDOWN       18
#define QDG_PULSE_CLIENT_UNBLOCK (-32)

typedef enum qdg_status {
    QDG_OK = 0,
    QDG_ERR_INVALID_ARG = -1,
    QDG_ERR_CRC_MISMATCH = -2,
    QDG_ERR_BAD_FRAME = -3,
    QDG_ERR_RING_FULL = -4,
    QDG_ERR_RING_EMPTY = -5,
    QDG_ERR_TIMEOUT = -6,
    QDG_ERR_UNBLOCKED = -7,
    QDG_ERR_CAPACITY = -8,
    QDG_ERR_SEQ_REPLAY = -9,
    QDG_ERR_CLOSED = -10,
    QDG_ERR_SYS = -11
} qdg_status_t;

typedef enum qdg_msg_type {
    QDG_MSG_HEARTBEAT = 1,
    QDG_MSG_SENSOR_SAMPLE = 2,
    QDG_MSG_ACTUATOR_CMD = 3,
    QDG_MSG_WATCHDOG_DIAG = 4,
    QDG_MSG_ACK = 5
} qdg_msg_type_t;

typedef enum qdg_safety_state {
    QDG_STATE_INIT = 0,
    QDG_STATE_NOMINAL = 1,
    QDG_STATE_DEGRADED = 2,
    QDG_STATE_SAFE_HALT = 3
} qdg_safety_state_t;

/* -------------------------------------------------------------------------
 * 1. Monotonic High-Resolution Clock API (qdg_clock.c)
 * ------------------------------------------------------------------------- */
typedef uint64_t (*qdg_clock_fn_t)(void *ctx);

uint64_t qdg_clock_now_ns(void);
uint64_t qdg_ns_delta(uint64_t start_ns, uint64_t end_ns);
void qdg_clock_set_override(qdg_clock_fn_t fn, void *ctx);
void qdg_clock_clear_override(void);
const char *qdg_backend_name(void);

/* -------------------------------------------------------------------------
 * 2. Deterministic 64-Byte Frame & CRC-32C Castagnoli Verifier (qdg_crc32c.c)
 * ------------------------------------------------------------------------- */
typedef struct qdg_frame {
    uint32_t magic;                             /* Offset 0:  0x514E5838 ("QNX8") */
    uint8_t  version;                           /* Offset 4:  QDG_FRAME_VERSION (2) */
    uint8_t  msg_type;                          /* Offset 5:  qdg_msg_type_t */
    uint8_t  priority;                          /* Offset 6:  QNX priority 1..255 */
    uint8_t  flags;                             /* Offset 7:  bitflags */
    uint32_t node_id;                           /* Offset 8:  logical task / node ID */
    uint32_t reserved_pad;                      /* Offset 12: explicit zeroed alignment */
    uint64_t seq_no;                            /* Offset 16: strictly monotonic sequence */
    uint64_t timestamp_ns;                      /* Offset 24: CLOCK_MONOTONIC ns */
    uint8_t  payload[QDG_FRAME_PAYLOAD_BYTES];  /* Offset 32: 28-byte deterministic payload */
    uint32_t crc32c;                            /* Offset 60: Castagnoli CRC-32C of [0..59] */
} qdg_frame_t;

_Static_assert(sizeof(qdg_frame_t) == QDG_FRAME_WIRE_BYTES,
               "qdg_frame_t must be exactly 64 bytes (one cache line)");

uint32_t qdg_crc32c_compute(const void *data, size_t len);
qdg_status_t qdg_frame_pack(qdg_frame_t *out_frame,
                            uint8_t msg_type,
                            uint8_t priority,
                            uint32_t node_id,
                            uint64_t seq_no,
                            uint64_t timestamp_ns,
                            const void *payload,
                            size_t payload_len);
qdg_status_t qdg_frame_verify(const qdg_frame_t *frame);

/* -------------------------------------------------------------------------
 * 3. Cache-Line Isolated Lock-Free SPSC Ring Buffer (qdg_ring.c)
 * ------------------------------------------------------------------------- */
typedef struct qdg_ring {
    _Alignas(64) atomic_size_t head;
    _Alignas(64) atomic_size_t tail;
    _Alignas(64) atomic_uint_fast64_t overflow_drops;
    _Alignas(64) atomic_uint_fast64_t total_pushed;
    _Alignas(64) atomic_uint_fast64_t total_popped;
    _Alignas(64) qdg_frame_t slots[QDG_RING_CAPACITY];
} qdg_ring_t;

void qdg_ring_init(qdg_ring_t *ring);
qdg_status_t qdg_ring_push(qdg_ring_t *ring, const qdg_frame_t *frame);
qdg_status_t qdg_ring_pop(qdg_ring_t *ring, qdg_frame_t *out_frame);
size_t qdg_ring_count(const qdg_ring_t *ring);
uint64_t qdg_ring_drops(const qdg_ring_t *ring);

/* -------------------------------------------------------------------------
 * 4. Native QNX Neutrino 8.0 IPC + Portable POSIX Rendezvous Fallback (qdg_ipc.c)
 * ------------------------------------------------------------------------- */
typedef struct qdg_pulse {
    int8_t   code;
    uint8_t  priority;
    uint16_t reserved;
    int32_t  value;
} qdg_pulse_t;

typedef enum qdg_recv_kind {
    QDG_RECV_NONE = 0,
    QDG_RECV_MESSAGE = 1,
    QDG_RECV_PULSE = 2
} qdg_recv_kind_t;

#if !defined(__QNXNTO__)
typedef enum qdg_slot_state {
    QDG_SLOT_FREE = 0,
    QDG_SLOT_SEND_PENDING = 1,
    QDG_SLOT_IN_REPLY = 2,
    QDG_SLOT_REPLY_READY = 3,
    QDG_SLOT_ERROR_READY = 4,
    QDG_SLOT_CLIENT_TIMED_OUT = 5
} qdg_slot_state_t;

typedef struct qdg_posix_slot {
    qdg_slot_state_t state;
    uint32_t         generation;
    qdg_frame_t      req;
    qdg_frame_t      rep;
    int              err_code;
    pthread_cond_t   client_cv;
} qdg_posix_slot_t;
#endif

typedef struct qdg_ipc_channel {
    bool initialized;
    bool closed;
#if defined(__QNXNTO__)
    int chid;
    int coid_self;
#else
    pthread_mutex_t  lock;
    pthread_cond_t   server_cv;
    qdg_posix_slot_t slots[QDG_POSIX_SLOT_CAP];
    qdg_pulse_t      pulses[QDG_POSIX_PULSE_CAP];
    size_t           pulse_count;
#endif
    atomic_uint_fast64_t msg_handled_ok;
    atomic_uint_fast64_t msg_crc_rejected;
    atomic_uint_fast64_t pulses_delivered;
    atomic_uint_fast64_t client_unblocks;
} qdg_ipc_channel_t;

typedef struct qdg_rcvid {
    int      slot_or_rcvid;
    uint32_t generation;
} qdg_rcvid_t;

qdg_status_t qdg_ipc_channel_init(qdg_ipc_channel_t *ch);
void qdg_ipc_channel_close(qdg_ipc_channel_t *ch);
void qdg_ipc_channel_destroy(qdg_ipc_channel_t *ch);

/* Client synchronous rendezvous: MsgSend + TimerTimeout(CLOCK_MONOTONIC) */
qdg_status_t qdg_ipc_send(qdg_ipc_channel_t *ch,
                          const qdg_frame_t *req,
                          qdg_frame_t *out_rep,
                          uint64_t timeout_ns);

/* Upward non-blocking priority pulse: MsgSendPulse (deadlock-free notification) */
qdg_status_t qdg_ipc_send_pulse(qdg_ipc_channel_t *ch,
                                uint8_t priority,
                                int8_t code,
                                int32_t value);

/* Server receive: delivers highest-priority pending pulse or next synchronous message */
qdg_status_t qdg_ipc_receive(qdg_ipc_channel_t *ch,
                             qdg_recv_kind_t *out_kind,
                             qdg_rcvid_t *out_rcvid,
                             qdg_frame_t *out_msg,
                             qdg_pulse_t *out_pulse,
                             uint64_t timeout_ns);

qdg_status_t qdg_ipc_reply(qdg_ipc_channel_t *ch,
                           qdg_rcvid_t rcvid,
                           const qdg_frame_t *rep);

qdg_status_t qdg_ipc_error(qdg_ipc_channel_t *ch,
                           qdg_rcvid_t rcvid,
                           int err_code);

/* -------------------------------------------------------------------------
 * 5. Fault-Tolerant Deterministic Watchdog Supervisor (qdg_watchdog.c)
 * ------------------------------------------------------------------------- */
typedef struct qdg_task_watch {
    bool     registered;
    uint32_t node_id;
    uint8_t  priority;
    char     name[QDG_TASK_NAME_MAX];
    uint64_t deadline_ns;
    uint64_t last_heartbeat_ns;
    uint64_t last_seq_no;
    uint32_t consecutive_misses;
    uint32_t max_misses_before_halt;
    uint32_t total_heartbeats;
    uint32_t total_faults;
} qdg_task_watch_t;

typedef struct qdg_watchdog {
    qdg_safety_state_t state;
    uint32_t           task_count;
    uint32_t           crc_fault_budget;
    uint32_t           crc_faults_observed;
    uint64_t           state_entered_ns;
    uint64_t           telemetry_seq;
    qdg_task_watch_t   tasks[QDG_MAX_SUPERVISED_TASKS];
    qdg_ring_t        *blackbox_ring; /* Optional non-owning pointer to lock-free ring */
} qdg_watchdog_t;

void qdg_watchdog_init(qdg_watchdog_t *wd,
                       uint32_t crc_fault_budget,
                       qdg_ring_t *blackbox_ring,
                       uint64_t now_ns);

qdg_status_t qdg_watchdog_register_task(qdg_watchdog_t *wd,
                                        uint32_t node_id,
                                        const char *name,
                                        uint8_t priority,
                                        uint64_t deadline_ns,
                                        uint32_t max_misses_before_halt,
                                        uint64_t now_ns);

qdg_status_t qdg_watchdog_ingest_frame(qdg_watchdog_t *wd,
                                       const qdg_frame_t *frame,
                                       uint64_t now_ns);

qdg_safety_state_t qdg_watchdog_poll(qdg_watchdog_t *wd, uint64_t now_ns);
const char *qdg_safety_state_str(qdg_safety_state_t state);

/* -------------------------------------------------------------------------
 * 6. QNX 8.0 Adaptive Partitioning (APS) & procmgr_ability Sandbox (qdg_aps_sandbox.c)
 * ------------------------------------------------------------------------- */
#define QDG_APS_MAX_PARTITIONS     8U   /* Matches QNX Neutrino 8-partition kernel limit */
#define QDG_APS_MIN_SYSTEM_PCT     10U  /* Guarantee >=10% CPU for System/procnto */

typedef struct qdg_aps_partition {
    bool     active;
    int16_t  aps_id;
    uint8_t  budget_pct;
    uint16_t critical_budget_ms;
    char     name[QDG_TASK_NAME_MAX];
    uint64_t window_used_ns;
    uint64_t critical_used_ns;
    bool     bankrupt_latched;
} qdg_aps_partition_t;

typedef struct qdg_aps_scheduler {
    uint16_t            window_size_ms;
    uint8_t             partition_count;
    uint8_t             system_remaining_pct;
    bool                abilities_locked;
    uint64_t            window_start_ns;
    qdg_aps_partition_t partitions[QDG_APS_MAX_PARTITIONS];
} qdg_aps_scheduler_t;

qdg_status_t qdg_aps_init(qdg_aps_scheduler_t *aps, uint16_t window_size_ms, uint64_t now_ns);
qdg_status_t qdg_aps_create_partition(qdg_aps_scheduler_t *aps,
                                      const char *name,
                                      uint8_t budget_pct,
                                      uint16_t critical_budget_ms,
                                      int16_t *out_aps_id);
qdg_status_t qdg_aps_account_slice(qdg_aps_scheduler_t *aps,
                                   int16_t aps_id,
                                   uint64_t exec_ns,
                                   bool is_critical_thread,
                                   uint64_t now_ns,
                                   bool *out_bankrupt);
qdg_status_t qdg_sandbox_lock_least_privilege(qdg_aps_scheduler_t *aps);

#ifdef __cplusplus
}
#endif

#endif /* QNX_DETGUARD_H */
