#ifndef QNX_DETGUARD_H
#define QNX_DETGUARD_H

#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE 1
#endif

/*
 * QNX-DeterministicGuard (qnx_detguard v3.0)
 * Zero-Allocation Deterministic ISO C11 Real-Time Microkernel IPC,
 * RFC 3720 CRC-32C Frame Verifier, Lock-Free SPSC Telemetry Ring,
 * QNX OS 8.0 SCHED_SPORADIC + CLOCK_THREAD_CPUTIME_ID Overrun Watchdog,
 * procmgr_ability() Least-Privilege Sandbox, and /dev/detguard Resource Manager
 * for QNX SDP 8.0 (Neutrino) & POSIX CI Hosts.
 *
 * QNX OS 8.0 Native Architecture Guarantees:
 *   1. Zero dynamic heap allocation (0 malloc/calloc/realloc/free in nm -u)
 *      across all runtime libraries and binaries.
 *   2. Zero legacy QNX 7.x APIs: removed discontinued <sys/sched_aps.h> (APS)
 *      and <sys/netmgr.h> (Qnet); uses authentic QNX OS 8.0 SCHED_SPORADIC,
 *      CLOCK_THREAD_CPUTIME_ID + TimerCreate/SIGEV_PULSE_INIT, 64-bit rcvid_t,
 *      fixed per-ability procmgr_ability() bitmasks, and /dev/detguard resmgr.
 *   3. Castagnoli CRC-32C (0x1EDC6F41 / reflected 0x82F63B78) deterministic
 *      64-byte wire frame authentication verified server-side on both QNX & POSIX.
 *   4. Cache-line isolated (_Alignas(64)) C11 acquire/release SPSC ring buffer.
 *   5. Priority-inheriting MsgSend/MsgReceive/MsgReply/MsgError/MsgSendPulse
 *      (omits _NTO_CHF_FIXED_PRIORITY; handles _PULSE_CODE_UNBLOCK with
 *      MsgError(unblock_rcvid, -1) preserving all 64 bits of rcvid_t).
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#if defined(__QNXNTO__)
#include <sys/neutrino.h>
#include <sys/siginfo.h>
#include <sys/procmgr.h>
#include <sys/iomsg.h>
#include <sys/resmgr.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Version, Constants & Error Codes
 * ------------------------------------------------------------------------- */
#define QDG_VERSION_STR          "3.0.0"
#define QDG_ENGINE_NAME          "qnx_detguard_v3"

#define QDG_FRAME_MAGIC          0x514E5838U /* ASCII "QNX8" */
#define QDG_FRAME_VERSION        3U
#define QDG_FRAME_PAYLOAD_BYTES  28U
#define QDG_FRAME_WIRE_BYTES     64U

#define QDG_RING_CAPACITY        256U /* Power of 2: 256 * 64B = 16 KiB */
#define QDG_RING_MASK            (QDG_RING_CAPACITY - 1U)

#define QDG_MAX_SUPERVISED_TASKS 16U
#define QDG_TASK_NAME_MAX        24U
#define QDG_POSIX_PULSE_CAP      64U
#define QDG_POSIX_SLOT_CAP       16U

/* Pulse codes compatible with QNX _PULSE_CODE_MINAVAIL.._PULSE_CODE_MAXAVAIL */
#define QDG_PULSE_HEARTBEAT      16
#define QDG_PULSE_WATCHDOG_TRIP  17
#define QDG_PULSE_SHUTDOWN       18
#define QDG_PULSE_CPU_OVERRUN    19
#define QDG_PULSE_CLIENT_UNBLOCK (-32)

/* QNX OS 8.0 Resource Manager & Named 2-Process Service Endpoints */
#define QDG_RESMGR_PATH          "/dev/detguard"
#define QDG_QNX_SERVICE_NAME     "qnx_detguard_v3"
#define QDG_DEFAULT_HOST_PORT    19808U
#define QDG_TELEMETRY_BUF_BYTES  1024U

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
    QDG_ERR_SYS = -11,
    QDG_ERR_OVERRUN = -12,
    QDG_ERR_EPERM = -13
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
 * 1. Monotonic Wall & Thread CPU Clock API (qdg_clock.c)
 * ------------------------------------------------------------------------- */
typedef uint64_t (*qdg_clock_fn_t)(void *ctx);

uint64_t qdg_clock_now_ns(void);
uint64_t qdg_thread_cputime_ns(void);
uint64_t qdg_ns_delta(uint64_t start_ns, uint64_t end_ns);
void qdg_sleep_ns(uint64_t duration_ns);
void qdg_clock_set_override(qdg_clock_fn_t fn, void *ctx);
void qdg_clock_clear_override(void);
const char *qdg_backend_name(void);

/* -------------------------------------------------------------------------
 * 2. Deterministic 64-Byte Frame & CRC-32C Castagnoli Verifier (qdg_crc32c.c)
 * ------------------------------------------------------------------------- */
typedef struct qdg_frame {
    uint32_t magic;                             /* Offset 0:  0x514E5838 ("QNX8") */
    uint8_t  version;                           /* Offset 4:  QDG_FRAME_VERSION (3) */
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
 * 4. Native QNX OS 8.0 IPC (64-bit rcvid_t) + POSIX Fallback (qdg_ipc.c)
 * ------------------------------------------------------------------------- */
#if defined(__QNXNTO__)
typedef rcvid_t qdg_native_rcvid_t;
#else
typedef int64_t qdg_native_rcvid_t;
#endif

_Static_assert(sizeof(qdg_native_rcvid_t) == 8U,
               "QNX OS 8.0 rcvid_t must be 64-bit signed to prevent truncation");

typedef struct qdg_pulse {
    int8_t             code;
    uint8_t            priority;
    uint16_t           reserved;
    int32_t            value;
    qdg_native_rcvid_t rcvid_value;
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
    qdg_native_rcvid_t id;
    uint32_t           generation;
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
    uint32_t           cpu_overruns_observed;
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

void qdg_watchdog_record_cpu_overrun(qdg_watchdog_t *wd,
                                     uint32_t subject_node_id,
                                     uint64_t now_ns);

qdg_safety_state_t qdg_watchdog_poll(qdg_watchdog_t *wd, uint64_t now_ns);
const char *qdg_safety_state_str(qdg_safety_state_t state);

/* -------------------------------------------------------------------------
 * 6. QNX OS 8.0 SCHED_SPORADIC Budgeter, CLOCK_THREAD_CPUTIME_ID Overrun
 *    Watchdog & procmgr_ability() Sandbox (qdg_sched_sandbox.c)
 * ------------------------------------------------------------------------- */
#define QDG_SPORADIC_MAX_TASKS     8U
#define QDG_MIN_SYSTEM_RESERVE_PCT 10U  /* Reserve >=10% CPU for procnto/System */

typedef struct qdg_sporadic_task {
    bool     active;
    int16_t  task_id;
    int      normal_priority;
    int      low_priority;
    int      current_priority;
    int      max_repl;
    uint64_t repl_period_ns;
    uint64_t init_budget_ns;
    uint64_t window_start_ns;
    uint64_t window_used_ns;
    uint64_t throttle_events;
    bool     throttled;
    char     name[QDG_TASK_NAME_MAX];
} qdg_sporadic_task_t;

typedef struct qdg_sched_sandbox {
    uint8_t             task_count;
    uint8_t             system_reserve_pct;
    bool                abilities_locked;
    uint64_t            total_throttles;
    uint64_t            fork_denials_verified;
    qdg_sporadic_task_t tasks[QDG_SPORADIC_MAX_TASKS];
} qdg_sched_sandbox_t;

typedef struct qdg_cpu_watchdog {
    bool     armed;
    int16_t  task_id;
    uint8_t  pulse_priority;
    uint64_t overrun_budget_ns;
    uint64_t start_cpu_ns;
    uint64_t overruns_detected;
#if defined(__QNXNTO__)
    int      timer_id;
#endif
} qdg_cpu_watchdog_t;

qdg_status_t qdg_sched_init(qdg_sched_sandbox_t *sb, uint64_t now_ns);
qdg_status_t qdg_sporadic_register(qdg_sched_sandbox_t *sb,
                                   const char *name,
                                   int normal_prio,
                                   int low_prio,
                                   uint64_t repl_period_ns,
                                   uint64_t init_budget_ns,
                                   int max_repl,
                                   uint64_t now_ns,
                                   int16_t *out_task_id);
qdg_status_t qdg_sporadic_configure_pthread_attr(const qdg_sched_sandbox_t *sb,
                                                 int16_t task_id,
                                                 pthread_attr_t *attr);
qdg_status_t qdg_sporadic_account_slice(qdg_sched_sandbox_t *sb,
                                        int16_t task_id,
                                        uint64_t exec_ns,
                                        uint64_t now_ns,
                                        bool *out_throttled);

qdg_status_t qdg_cpu_watchdog_arm(qdg_cpu_watchdog_t *cw,
                                  qdg_ipc_channel_t *notify_ch,
                                  int16_t task_id,
                                  uint8_t pulse_priority,
                                  uint64_t overrun_budget_ns);
qdg_status_t qdg_cpu_watchdog_check(qdg_cpu_watchdog_t *cw,
                                    qdg_ipc_channel_t *notify_ch,
                                    uint64_t simulated_extra_ns,
                                    bool *out_overrun);
void qdg_cpu_watchdog_disarm(qdg_cpu_watchdog_t *cw);

qdg_status_t qdg_sandbox_lock_least_privilege(qdg_sched_sandbox_t *sb);
qdg_status_t qdg_sandbox_guarded_fork(qdg_sched_sandbox_t *sb, int *out_errno);
const char *qdg_sandbox_enforcement_mode(void);

/* -------------------------------------------------------------------------
 * 7. QNX OS 8.0 /dev/detguard Resource Manager & 2-Process IPC (qdg_resmgr.c)
 * ------------------------------------------------------------------------- */
typedef enum qdg_proc_cmd {
    QDG_CMD_FRAME = 1,
    QDG_CMD_TELEMETRY = 2,
    QDG_CMD_INJECT_DEADLINE_MISS = 3,
    QDG_CMD_INJECT_BUDGET_OVERRUN = 4,
    QDG_CMD_PROBE_SANDBOX_FORK = 5,
    QDG_CMD_SHUTDOWN = 6
} qdg_proc_cmd_t;

typedef struct qdg_proc_req {
    uint32_t    magic;   /* QDG_FRAME_MAGIC */
    uint32_t    cmd;     /* qdg_proc_cmd_t */
    uint64_t    arg_u64; /* Optional advance_ns or exec_ns */
    qdg_frame_t frame;   /* 64-byte wire frame for QDG_CMD_FRAME */
} qdg_proc_req_t;

_Static_assert(sizeof(qdg_proc_req_t) == 80U,
               "qdg_proc_req_t must be 80 bytes fixed-width wire layout");

typedef struct qdg_proc_rep {
    int32_t  status;                           /* qdg_status_t */
    int32_t  sys_errno;                        /* e.g. EBADMSG, EPERM, 0 */
    uint32_t safety_state;                     /* qdg_safety_state_t */
    uint32_t text_len;                         /* Valid bytes in text[] */
    char     text[QDG_TELEMETRY_BUF_BYTES];    /* /dev/detguard telemetry JSON */
} qdg_proc_rep_t;

typedef struct qdg_resmgr_state {
    qdg_watchdog_t      watchdog;
    qdg_ring_t          ring;
    qdg_sched_sandbox_t sandbox;
    qdg_ipc_channel_t   pulse_ch;
    qdg_cpu_watchdog_t  cpu_wd;
    int16_t             aeb_task_id;
    int16_t             hmi_task_id;
    uint64_t            frames_ok;
    uint64_t            frames_crc_rejected;
    uint64_t            requests_served;
    uint64_t            virtual_clock_offset_ns;
    char                telemetry_buf[QDG_TELEMETRY_BUF_BYTES];
    size_t              telemetry_len;
    bool                running;
} qdg_resmgr_state_t;

typedef struct qdg_proc_client {
    bool connected;
#if defined(__QNXNTO__)
    int  coid;
#else
    int  sock_fd;
#endif
} qdg_proc_client_t;

qdg_status_t qdg_resmgr_state_init(qdg_resmgr_state_t *st, bool lock_sandbox);
void qdg_resmgr_state_destroy(qdg_resmgr_state_t *st);
size_t qdg_resmgr_format_telemetry_json(const qdg_resmgr_state_t *st,
                                        char *out_buf,
                                        size_t out_cap);
void qdg_resmgr_handle_request(qdg_resmgr_state_t *st,
                               const qdg_proc_req_t *req,
                               qdg_proc_rep_t *rep);

/* Start /dev/detguard resmgr + 2-process IPC server (blocks until SHUTDOWN or max_reqs) */
qdg_status_t qdg_resmgr_serve(qdg_resmgr_state_t *st,
                              uint16_t host_port,
                              uint32_t max_requests,
                              uint16_t *out_bound_port,
                              int ready_notify_fd);

/* Separate-process client API (name_open on QNX OS 8.0; 127.0.0.1 loopback on POSIX host) */
qdg_status_t qdg_proc_client_connect(qdg_proc_client_t *cli, uint16_t host_port);
qdg_status_t qdg_proc_client_call(qdg_proc_client_t *cli,
                                  const qdg_proc_req_t *req,
                                  qdg_proc_rep_t *rep);
void qdg_proc_client_close(qdg_proc_client_t *cli);

#ifdef __cplusplus
}
#endif

#endif /* QNX_DETGUARD_H */
