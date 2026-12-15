/* cg_monitor - CHRONOGATE server process (QNX SDP 8.0). Built with SDP 8.0 and run on QNX 8.0 x86_64
 * in QEMU since 2026-12-13 (docs/qnx_qemu_run.md); not yet on hardware.
 *
 * Receive loop order follows the QNX SDP 8.0 name_attach() example:
 *   rcvid == -1  -> MsgReceive error (EINTR: the loop re-checks the stop flag)
 *   rcvid ==  0  -> pulse: DISCONNECT (session cleanup + ConnectDetach), UNBLOCK, our timer tick
 *   type <= _IO_MAX -> system message: MsgError(ENOSYS)  [first 16 printed: day-1 probe]
 *   otherwise    -> application protocol: validate + dispatch (core/cg_dispatch.c)
 *
 * Replies: MsgReply(rcvid, reply_len, &reply, reply_len) - the client learns the reply length from
 * the MsgSend() return value (protocol 2, see cg_protocol.h).
 *
 * Start-up is all-or-nothing (audit P0-04): signal handlers, the clock, name_attach, the self
 * connection and the periodic timer pulse must all succeed, otherwise the monitor exits non-zero
 * with an INCOMPLETE server_summary.json. Window timeouts and silence detection depend on that
 * pulse, so there is no "run without timer" mode.
 *
 * Logging never happens between MsgReceive and MsgReply of a FRAME_BATCH: events go to a RAM ring
 * and are written after the reply and on timer pulses; the cost of each drain is measured
 * (drain_ns_* in the summary) because it delays the next MsgReceive. FLUSH is the exception: the
 * log is drained and fflush()ed BEFORE the FLUSH_ACK, so LOGS_DRAINED in the ACK is true.
 * Any log I/O error stops the monitor (INCOMPLETE): it never keeps serving without its log.
 *
 * Optional transport "ring" (--shm-ring, docs/shm_ring.md): the session owner may ask for a shared
 * request ring (RING_ATTACH, answered here, never by the dispatcher). Its FRAME_BATCH requests then
 * arrive through anonymous, sealed shared memory that only its pid can open, with a pulse as the
 * doorbell; each is copied into private memory, served by the same cg_server_dispatch, and its reply
 * is published in the ring with MsgDeliverEvent. Before any message of the owner is dispatched, its
 * ring is drained, so batches and control requests keep the order the client sent them in. Without
 * --shm-ring nothing of this runs and RING_ATTACH is refused by the dispatcher like any unknown type.
 *
 * Build flags:
 *   -DCG_ENABLE_DEMO_SHUTDOWN=1  accept SHUTDOWN from the session owner (isolated tests only)
 *   -DCG_ACCEPT_IO_CONNECT=1     reply EOK to _IO_CONNECT - only if the day-1 probe shows that
 *                                name_open() on your target needs it (default off)
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "../common/cg_qnx_util.h"
#include "../common/cg_ring_qnx.h"
#include "cg_config.h"
#include "cg_core.h"
#include "cg_dispatch.h"
#include "cg_log.h"
#include "cg_async_log.h"
#include "cg_protocol.h"
#include "cg_ring.h"
#include "cg_runio.h"
#include "cg_sha256.h"
#include "cg_summary.h"

#ifndef CG_ENABLE_DEMO_SHUTDOWN
#define CG_ENABLE_DEMO_SHUTDOWN 0
#endif
#ifndef CG_ACCEPT_IO_CONNECT
#define CG_ACCEPT_IO_CONNECT 0
#endif
#ifndef CG_TEST_FAIL_TIMER
#define CG_TEST_FAIL_TIMER 0 /* test builds only: simulate a timer_create() failure (T04) */
#endif

#define CG_PULSE_CODE_TICK (_PULSE_CODE_MINAVAIL + 1)
#define CG_PROBE_MAX 16

typedef union {
    struct _pulse pulse;
    uint16_t type; /* first 16 bits of every QNX message */
    cg_frame_batch_wire_t batch;
    uint8_t raw[CG_MAX_WIRE_BYTES + 1u]; /* +1: an oversized request is visible in msglen */
} cg_receive_buffer_t;

static volatile sig_atomic_t g_stop = 0;

/* large state lives in static storage, not on the stack */
static cg_core_t g_core;
static cg_server_summary_t g_ss;
static cg_log_t g_log;
static cg_async_log_t *g_writer;
static uint64_t g_reply_total, g_reply_max, g_reply_count, g_core_total, g_handler_total;
static int g_profile, g_coalesce;
/* CG-104: the longest the receive thread waits for the async log writer, per wait (--log-wait-budget).
 * A wait that runs out stops the monitor: the run is INCOMPLETE (stop "log_timeout"). */
static uint64_t g_log_wait_budget_ns = UINT64_C(10000000000);

static void profile_reply(uint64_t start)
{
    uint64_t t;
    if (!g_profile) return;
    if (cg_qnx_now(&t) != 0 || t < start) { g_ss.clock_errors++; return; }
    uint64_t elapsed = t - start;
    g_reply_total += elapsed;
    if (elapsed > g_reply_max) g_reply_max = elapsed;
    g_reply_count++;
}
static cg_server_t g_server;
static cg_receive_buffer_t g_rx;
static cg_reply_buffer_t g_reply;

static cg_tick_stats_t g_ticks;
static uint64_t g_tick_ns;

/* optional shared-memory ring of the session owner (--shm-ring) */
typedef struct {
    int enabled;
    int attached;
    int fd;
    cg_ring_t *ring;
    size_t bytes;
    shm_handle_t handle;
    uint64_t owner;              /* client id (scoid) of the process that attached it */
    rcvid_t rcvid;               /* of RING_ATTACH: MsgDeliverEvent target */
    struct sigevent event;       /* registered by the client */
    cg_ring_consumer_t cons;
    uint64_t attaches;
    uint64_t requests;
    uint64_t doorbells;
    uint64_t stray_doorbells;    /* pulses from anyone but the owner, or with no ring */
    uint64_t refused;            /* requests other than FRAME_BATCH */
    uint64_t deliver_errors;
    uint64_t broken;             /* rings dropped because the owner wrote what no correct client writes */
} ring_state_t;

static ring_state_t g_rs = { .fd = -1 };
static union {
    cg_frame_batch_wire_t batch;
    uint8_t raw[CG_RING_REQ_CAP];
} g_ring_rx;                     /* private copy of each ring request: shared bytes are never parsed */
static cg_reply_buffer_t g_ring_reply;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1; /* only async-signal-safe work here; cleanup happens in main */
}

static uint64_t clock_cb(void *ctx)
{
    uint64_t t = 0;
    (void)ctx;
    if (cg_qnx_now(&t) != 0) g_ss.clock_errors++;
    return t;
}

static void usage(void)
{
    fprintf(stderr, "usage: cg_monitor -c CONFIG -o RUN_DIR -r RUN_ID [--overwrite] [--fsync] [--shm-ring] [--async-log] [--coalesce-log] [--log-wait-budget DURATION] [--profile]\n");
}

static uint64_t client_id_from_scoid(int scoid)
{
    return (uint64_t)(uint32_t)scoid;
}

/* why the log stopped the monitor: a bounded wait for the writer ran out, or an I/O error */
static const char *log_stop_reason(void)
{
    return g_writer != NULL && g_writer->timed_out ? "log_timeout" : "io_error";
}

/* drain (or barrier) with its cost measured: it delays the next MsgReceive */
static int drain_measured(int barrier, int tick)
{
    uint64_t t0 = 0;
    uint64_t t1 = 0;
    int rc;
    const int c0 = cg_qnx_now(&t0);
    if (g_coalesce && g_writer && !barrier && !tick)
        rc = cg_async_accumulate(g_writer, &g_log);
    else rc = g_writer ? cg_async_submit(g_writer, &g_log, barrier) : barrier ? cg_log_barrier(&g_log) : cg_log_drain(&g_log);
    if (c0 != 0 || cg_qnx_now(&t1) != 0 || t1 < t0) {
        g_ss.clock_errors++;           /* a missing measurement is reported, never recorded as 0 */
    } else {
        cg_drain_stats_update(&g_ss, t1 - t0); /* P0-08: count, max, histogram, over-budget */
    }
    return rc;
}

/* FRAME_BATCH bookkeeping after the client was answered; arrival = when the request was taken */
static void log_batch(const cg_dispatch_result_t *res, uint64_t arrival, uint64_t before_reply)
{
    cg_batch_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.batch_id = res->batch_id;
    rec.request_id = res->request_id;
    rec.attempt = res->attempt;
    rec.session_id = g_server.session_id;
    rec.arrival_ns = arrival;
    rec.core_ns = res->core_ns;
    rec.handler_ns = before_reply >= arrival ? before_reply - arrival : 0u;
    rec.frames = res->frames;
    rec.accepted = res->accepted;
    rec.rejected = res->rejected;
    rec.status = res->status;
    rec.queue_depth = res->queue_depth;
    rec.queue_capacity = res->queue_capacity;
    rec.pending_windows = res->pending_windows;
    rec.pending_capacity = res->pending_capacity;
    if (res->pending_windows > g_ss.pending_windows_max) g_ss.pending_windows_max = res->pending_windows;
    g_core_total += rec.core_ns;
    g_handler_total += rec.handler_ns;
    cg_log_batch(&g_log, &rec);
}

static void ring_detach(void)
{
    if (g_rs.ring != NULL) (void)munmap(g_rs.ring, g_rs.bytes);
    if (g_rs.fd != -1) (void)close(g_rs.fd);
    if (g_rs.attached) (void)shm_delete_handle(g_rs.handle); /* fails harmlessly once the client opened it */
    g_rs.ring = NULL;
    g_rs.fd = -1;
    g_rs.attached = 0;
}

static void ring_break(const char *what, int e)
{
    fprintf(stderr, "cg_monitor: ring: %s: %s; the ring is dropped, the client's batches time out\n", what,
            strerror(e));
    g_rs.broken++;
    ring_detach();
}

/* RING_ATTACH from the session owner: anonymous, sealed shared memory that only its pid can open. */
static void ring_attach(rcvid_t rcvid, const struct _msg_info *info, int64_t msglen)
{
    cg_ring_attach_msg_t m;
    cg_ring_attach_reply_t rep;
    const uint64_t client = client_id_from_scoid(info->scoid);
    long page = sysconf(_SC_PAGESIZE);
    shm_handle_t handle = 0;
    size_t bytes;
    void *p;
    int fd;
    int e;

    if (msglen != (int64_t)sizeof(m)) { (void)MsgError(rcvid, EINVAL); return; }
    memcpy(&m, g_rx.raw, sizeof(m));
    if (m.version != CG_RING_ATTACH_VERSION || m.magic != CG_WIRE_MAGIC || m.total_bytes != (uint32_t)sizeof(m) ||
        m.reserved0 != 0u) {
        (void)MsgError(rcvid, EINVAL);
        return;
    }
    if (!g_server.session_active || g_server.session_client != client) { (void)MsgError(rcvid, EPERM); return; }
    if (g_rs.attached) { (void)MsgError(rcvid, EBUSY); return; }
    if (page <= 0) page = 4096;
    bytes = (sizeof(cg_ring_t) + (size_t)page - 1u) / (size_t)page * (size_t)page;

    fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
    if (fd == -1) { e = errno; goto fail; }
    /* sealed: the client cannot resize the object under our mapping (no SIGBUS here) */
    if (shm_ctl(fd, SHMCTL_ANON | SHMCTL_SEAL, 0, bytes) == -1) { e = errno; (void)close(fd); goto fail; }
    p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { e = errno; (void)close(fd); goto fail; }
    cg_ring_init((cg_ring_t *)p);
    if (shm_create_handle(fd, info->pid, O_RDWR, &handle, 0) == -1) {
        e = errno;
        (void)munmap(p, bytes);
        (void)close(fd);
        goto fail;
    }
    g_rs.fd = fd;
    g_rs.ring = (cg_ring_t *)p;
    g_rs.bytes = bytes;
    g_rs.handle = handle;
    g_rs.owner = client;
    g_rs.rcvid = rcvid;
    g_rs.event = m.event;
    cg_ring_consumer_init(&g_rs.cons);
    g_rs.attached = 1;
    g_rs.attaches++;

    memset(&rep, 0, sizeof(rep));
    rep.message_type = CG_REPLY_RING_ATTACH;
    rep.version = CG_RING_ATTACH_VERSION;
    rep.handle = (uint64_t)handle;
    rep.bytes = (uint64_t)bytes;
    rep.slots = CG_RING_SLOTS;
    if (MsgReply(rcvid, (long)sizeof(rep), &rep, sizeof(rep)) == -1) {
        fprintf(stderr, "cg_monitor: MsgReply(RING_ATTACH): %s\n", strerror(errno));
        g_ss.reply_errors++;
        ring_detach();
        return;
    }
    printf("cg_monitor: ring attached for pid %d: %zu bytes, %u slots\n", (int)info->pid, bytes, CG_RING_SLOTS);
    (void)fflush(stdout);
    return;
fail:
    fprintf(stderr, "cg_monitor: RING_ATTACH: %s\n", strerror(e));
    (void)MsgError(rcvid, e);
}

/* Serves every request the owner posted, in ticket order, then rings its doorbell once. */
static void ring_drain(void)
{
    uint64_t served = 0;
    while (g_rs.attached) {
        cg_dispatch_result_t res;
        uint64_t ticket = 0;
        uint64_t arrival = 0;
        uint64_t before_reply = 0;
        size_t len = 0;
        uint16_t type = 0;
        int e = cg_ring_take(g_rs.ring, &g_rs.cons, g_ring_rx.raw, sizeof(g_ring_rx.raw), &len, &ticket);
        if (e == EAGAIN) break;
        if (e != 0) { ring_break("take", e); break; }
        served++;
        if (cg_qnx_now(&arrival) != 0) {
            g_ss.clock_errors++;
            (void)cg_ring_complete(g_rs.ring, &g_rs.cons, ticket, NULL, 0, EIO);
            break;
        }
        if (len >= sizeof(type)) memcpy(&type, g_ring_rx.raw, sizeof(type));
        if (type != CG_MSG_FRAME_BATCH) {          /* control requests stay on MsgSend */
            g_rs.refused++;
            (void)cg_ring_complete(g_rs.ring, &g_rs.cons, ticket, NULL, 0, EINVAL);
            continue;
        }
        memset(&g_ring_reply, 0, sizeof(g_ring_reply));
        cg_server_dispatch(&g_server, g_ring_rx.raw, len, g_rs.owner, arrival, &g_ring_reply, &res);
        if (cg_qnx_now(&before_reply) != 0) { g_ss.clock_errors++; before_reply = arrival; }
        if (res.kind == CG_DISPATCH_ERROR)
            e = cg_ring_complete(g_rs.ring, &g_rs.cons, ticket, NULL, 0, res.error > 0 ? res.error : EINVAL);
        else
            e = cg_ring_complete(g_rs.ring, &g_rs.cons, ticket, &g_ring_reply, res.reply_len, 0);
        if (e != 0) { g_ss.reply_errors++; ring_break("complete", e); break; }
        if (res.is_batch) profile_reply(before_reply);
        g_rs.requests++;
        if (res.is_batch) log_batch(&res, arrival, before_reply);
    }
    if (served > 0u && g_rs.attached && MsgDeliverEvent(g_rs.rcvid, &g_rs.event) == -1) g_rs.deliver_errors++;
    if (served > 0u) (void)drain_measured(0, 0);
}

static void handle_pulse(const struct _pulse *p, uint64_t now)
{
    switch (p->code) {
    case _PULSE_CODE_DISCONNECT:
        if (g_rs.attached && client_id_from_scoid(p->scoid) == g_rs.owner) {
            ring_drain();   /* what the owner posted before it went away is served first */
            ring_detach();
        }
        /* all connections of a client are gone (name_close or a crash): close its windows,
         * confirm gaps, push the log to the OS, then release the server connection */
        cg_server_client_disconnected(&g_server, client_id_from_scoid(p->scoid), now);
        (void)drain_measured(1, 0);
        (void)ConnectDetach(p->scoid);
        break;
    case _PULSE_CODE_UNBLOCK:
        /* every request is replied before the next MsgReceive, so nothing is held here.
         * Consequence (channel has _NTO_CHF_UNBLOCK): a client timeout in REPLY state only
         * returns once we have replied - see docs/protocol.md, "Timeouts". */
        break;
    case CG_PULSE_CODE_TICK:
        /* the pulse only says "look at the clock": timeouts use `now`, never a pulse count */
        cg_tick_stats_update(&g_ticks, now, g_tick_ns);
        cg_server_tick(&g_server, now);
        (void)drain_measured(0, 1);
        break;
    case CG_PULSE_CODE_RING:
        /* doorbell: only the ring's owner can ring it */
        if (g_rs.attached && client_id_from_scoid(p->scoid) == g_rs.owner) {
            g_rs.doorbells++;
            ring_drain();
        } else {
            g_rs.stray_doorbells++;
        }
        break;
    default:
        break;
    }
}

int main(int argc, char **argv)
{
    const char *config_path = NULL;
    const char *run_dir = NULL;
    const char *run_id = NULL;
    int overwrite = 0;
    int do_fsync = 0;
    cg_config_t cfg;
    char err[512];
    char path[600];
    name_attach_t *attach = NULL;
    int self_coid = -1;
    timer_t timer_id = (timer_t)0;
    int timer_created = 0;
    int log_open = 0;
    int async_log = 0;
    const char *stop_reason = "startup_error";
    unsigned probes = 0;
    uint64_t now = 0;
    struct sigaction sa;
    cg_reasons_t reasons;
    const char *status;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--overwrite") == 0) { overwrite = 1; continue; }
        if (strcmp(argv[i], "--fsync") == 0) { do_fsync = 1; continue; }
        if (strcmp(argv[i], "--async-log") == 0) { async_log = 1; continue; }
        if (strcmp(argv[i], "--coalesce-log") == 0) { async_log = g_coalesce = 1; continue; }
        if (strcmp(argv[i], "--profile") == 0) { g_profile = 1; continue; }
        if (strcmp(argv[i], "--shm-ring") == 0) { g_rs.enabled = 1; continue; }
        if (i + 1 >= argc) { usage(); return 2; }
        if (strcmp(argv[i], "-c") == 0) config_path = argv[++i];
        else if (strcmp(argv[i], "-o") == 0) run_dir = argv[++i];
        else if (strcmp(argv[i], "-r") == 0) run_id = argv[++i];
        else if (strcmp(argv[i], "--log-wait-budget") == 0) {
            if (cg_parse_duration_ns(argv[++i], &g_log_wait_budget_ns) != 0) { usage(); return 2; }
        }
        else { usage(); return 2; }
    }
    if (config_path == NULL || run_dir == NULL || run_id == NULL) { usage(); return 2; }
    if (!cg_run_id_valid(run_id)) {
        fprintf(stderr, "cg_monitor: run id must be 1..63 characters of [A-Za-z0-9._-]\n");
        return 2;
    }

    memset(&g_ss, 0, sizeof(g_ss));
    g_ss.run_id = run_id;
    g_ss.mode = "qnx";
    g_ss.fsync_enabled = do_fsync;
    g_ss.core_static_bytes = sizeof(g_core);
    g_ss.log_static_bytes = sizeof(g_log) + sizeof(g_rx);

    if (cg_config_load(config_path, &cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_monitor: config: %s\n", err);
        return 1;
    }
    g_ss.capacity_envelope = cg_envelope_status_name(cg_config_report_envelope(&cfg, "CHRONOGATE", stderr));
    g_tick_ns = cfg.tick_ns;
    if (cg_sha256_file(config_path, g_ss.config_sha256, NULL) != 0) {
        fprintf(stderr, "cg_monitor: cannot read %s\n", config_path);
        return 1;
    }
    if (cg_prepare_run_dir(run_dir, overwrite, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_monitor: %s\n", err);
        return 1;
    }
    if (cg_log_open(&g_log, run_dir, run_id) != 0) {
        fprintf(stderr, "cg_monitor: cannot open logs in %s: %s\n", run_dir, strerror(g_log.io_errno));
        return 1;
    }
    log_open = 1;
    if (async_log) {
        sigset_t mask, prior;
        sigemptyset(&mask);
        sigaddset(&mask, SIGTERM);
        sigaddset(&mask, SIGINT);
        /* Only the receive thread should handle shutdown signals. */
        if (pthread_sigmask(SIG_BLOCK, &mask, &prior) != 0) goto cleanup;
        cg_async_log_t *a = calloc(1, sizeof(*a));
        int error = a ? cg_async_start(a, &g_log) : ENOMEM;
        if (error == 0) { g_writer = a; a->profile = g_profile; a->wait_budget_ns = g_log_wait_budget_ns; }
        else free(a);
        if (pthread_sigmask(SIG_SETMASK, &prior, NULL) != 0 || error != 0) {
            fprintf(stderr, "cg_monitor: async log startup failed\n");
            goto cleanup;
        }
    }
    if (cg_path_join(path, sizeof(path), run_dir, "config.conf") != 0 || cg_copy_file(config_path, path) != 0) {
        fprintf(stderr, "cg_monitor: cannot copy the config into %s\n", run_dir);
        goto cleanup;
    }
    if (cg_core_init(&g_core, &cfg, cg_log_event_sink, &g_log) != 0) {
        fprintf(stderr, "cg_monitor: core init failed\n");
        goto cleanup;
    }
    cg_core_set_window_sink(&g_core, cg_log_window_sink, &g_log);
    cg_server_init(&g_server, &g_core, clock_cb, NULL, CG_ENABLE_DEMO_SHUTDOWN);
    cg_sha256_hex(g_server.config_digest, g_ss.config_digest);
    g_ss.drain_budget_ns = cfg.drain_budget_ns;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sa.sa_flags = 0; /* no SA_RESTART: MsgReceive must return EINTR */
    if (sigemptyset(&sa.sa_mask) != 0 || sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
        fprintf(stderr, "cg_monitor: sigaction: %s\n", strerror(errno));
        goto cleanup;
    }
    if (cg_qnx_now(&now) != 0) {
        fprintf(stderr, "cg_monitor: CLOCK_MONOTONIC unavailable\n");
        g_ss.clock_errors++;
        stop_reason = "clock_error";
        goto cleanup;
    }

    attach = name_attach(NULL, cfg.service_name, 0);
    if (attach == NULL) {
        fprintf(stderr, "cg_monitor: name_attach(%s): %s\n", cfg.service_name, strerror(errno));
        goto cleanup;
    }

    /* mandatory periodic pulse into our own channel (audit P0-04) */
    self_coid = ConnectAttach(0, 0, attach->chid, _NTO_SIDE_CHANNEL, 0);
    if (self_coid == -1) {
        fprintf(stderr, "cg_monitor: ConnectAttach(self): %s\n", strerror(errno));
        stop_reason = "timer_init_failed";
        goto cleanup;
    } else {
        struct sigevent ev;
        struct itimerspec its;
        SIGEV_PULSE_INIT(&ev, self_coid, SIGEV_PULSE_PRIO_INHERIT, CG_PULSE_CODE_TICK, 0);
        if (CG_TEST_FAIL_TIMER) errno = EAGAIN;
        if (CG_TEST_FAIL_TIMER || timer_create(CLOCK_MONOTONIC, &ev, &timer_id) != 0) {
            fprintf(stderr, "cg_monitor: timer_create: %s\n", strerror(errno));
            stop_reason = "timer_init_failed";
            goto cleanup;
        }
        timer_created = 1;
        its.it_value = cg_qnx_timespec(cfg.tick_ns);
        its.it_interval = cg_qnx_timespec(cfg.tick_ns);
        if (timer_settime(timer_id, 0, &its, NULL) != 0) {
            fprintf(stderr, "cg_monitor: timer_settime: %s\n", strerror(errno));
            stop_reason = "timer_init_failed";
            goto cleanup;
        }
        g_ss.timer_ok = 1;
    }

    printf("cg_monitor: serving /dev/name/local/%s (pid %d, chid %d), run %s in %s, shutdown %s, "
           "core %zu B + log %zu B static\n",
           cfg.service_name, (int)getpid(), attach->chid, run_id, run_dir,
           CG_ENABLE_DEMO_SHUTDOWN ? "ENABLED" : "disabled", sizeof(g_core), sizeof(g_log));
    (void)fflush(stdout);

    stop_reason = "signal";
    while (!g_stop) {
        struct _msg_info info;
        cg_dispatch_result_t res;
        rcvid_t rcvid;
        uint64_t before_reply = 0;
        int64_t msglen;
        uint16_t type;

        rcvid = MsgReceive(attach->chid, &g_rx, sizeof(g_rx), &info);
        if (rcvid == -1) {
            if (errno == EINTR) continue; /* loop condition re-checks g_stop */
            fprintf(stderr, "cg_monitor: MsgReceive: %s\n", strerror(errno));
            stop_reason = "receive_error";
            break;
        }
        if (cg_qnx_now(&now) != 0) {
            g_ss.clock_errors++;
            if (rcvid > 0) (void)MsgError(rcvid, EIO);
            stop_reason = "clock_error"; break;
        }
        if (rcvid == 0) {
            handle_pulse(&g_rx.pulse, now);
            if (cg_log_failed(&g_log)) { stop_reason = log_stop_reason(); break; }
            continue;
        }

        msglen = (int64_t)info.msglen; /* bytes actually copied; never larger than g_rx */
        if (msglen < (int64_t)sizeof(uint16_t)) {
            (void)MsgError(rcvid, EINVAL);
            continue;
        }
        memcpy(&type, g_rx.raw, sizeof(type));
        if (type <= _IO_MAX) {
            g_ss.system_messages++;
            if (probes < CG_PROBE_MAX) {
                fprintf(stderr, "cg_monitor: probe: system message type=0x%04x msglen=%" PRId64 "%s\n",
                        type, msglen, CG_ACCEPT_IO_CONNECT && type == _IO_CONNECT ? " -> EOK" : " -> ENOSYS");
                probes++;
            }
#if CG_ACCEPT_IO_CONNECT
            if (type == _IO_CONNECT) {
                (void)MsgReply(rcvid, EOK, NULL, 0);
                continue;
            }
#endif
            (void)MsgError(rcvid, ENOSYS);
            continue;
        }

        if (g_rs.enabled && type == CG_MSG_RING_ATTACH) {
            ring_attach(rcvid, &info, msglen);
            continue;
        }
        /* the owner's ring first: a batch it posted before this message is served before it */
        if (g_rs.attached && client_id_from_scoid(info.scoid) == g_rs.owner) ring_drain();

        memset(&g_reply, 0, sizeof(g_reply));
        cg_server_dispatch(&g_server, g_rx.raw, (size_t)msglen, client_id_from_scoid(info.scoid), now, &g_reply, &res);
        if (res.flush_barrier) {
            /* FLUSH: logs reach the OS before the ACK claims LOGS_DRAINED */
            cg_server_finish_flush(&g_reply, drain_measured(1, 0) == 0);
        }
        if (cg_qnx_now(&before_reply) != 0) { g_ss.clock_errors++; before_reply = now; }
        if (res.kind == CG_DISPATCH_ERROR) {
            (void)MsgError(rcvid, res.error);
        } else if (MsgReply(rcvid, (long)res.reply_len, &g_reply, res.reply_len) == -1) {
            fprintf(stderr, "cg_monitor: MsgReply: %s\n", strerror(errno));
            g_ss.reply_errors++;
        }

        /* everything below runs after the client was unblocked */
        if (res.is_batch) { profile_reply(before_reply); log_batch(&res, now, before_reply); }
        if (res.request_type == CG_MSG_HELLO && g_server.session_active) g_ss.sessions = g_server.next_session_id;
        (void)drain_measured(0, 0);
        if (cg_log_failed(&g_log)) { stop_reason = log_stop_reason(); break; }
        if (g_ss.clock_errors != 0u) { stop_reason = "clock_error"; break; }
        if (res.stop) { stop_reason = "shutdown"; break; }
    }

cleanup:
    /* single cleanup path for every exit reason */
    if (g_server.session_active) {
        uint64_t cleanup_now = now;
        if (cg_qnx_now(&cleanup_now) != 0) { g_ss.clock_errors++; cleanup_now = now; }
        cg_server_client_disconnected(&g_server, g_server.session_client, cleanup_now);
    }
    ring_detach();
    if (timer_created && timer_delete(timer_id) != 0) fprintf(stderr, "cg_monitor: timer_delete: %s\n", strerror(errno));
    if (self_coid != -1) (void)ConnectDetach(self_coid);
    if (attach != NULL && name_detach(attach, 0) != 0) fprintf(stderr, "cg_monitor: name_detach: %s\n", strerror(errno));

    g_ss.stop_reason = stop_reason;
    g_ss.ticks = g_ticks.ticks;
    g_ss.late_ticks = g_ticks.late;
    g_ss.tick_interval_max_ns = g_ticks.interval_max_ns;
    int writer_hung = 0;
    if (g_writer) {
        const int stopped = cg_async_stop(g_writer, &g_log);
        if (stopped == CG_ASYNC_HUNG) {
            /* The writer is blocked in I/O on the log streams: they and the writer's page must not
             * be touched, closed or freed. Record the failure, write the summary, leave with _exit. */
            writer_hung = 1;
            g_ss.stop_reason = "log_timeout";
            fprintf(stderr, "cg_monitor: log writer still blocked after %" PRIu64 " ns; run INCOMPLETE\n",
                    g_log_wait_budget_ns);
        } else if (stopped != 0) g_ss.stop_reason = log_stop_reason();
    }
    if (g_writer && !writer_hung) {
        if (g_profile) fprintf(stderr, "handoff_profile coalesced=%" PRIu64 " copy_ns=%" PRIu64
            " wait_ns=%" PRIu64 " flush_ns=%" PRIu64 "\n", g_writer->coalesced,
            g_writer->copy_ns, g_writer->wait_ns, g_writer->flush_ns);
        g_ss.clock_errors += g_writer->clock_errors + g_writer->writer_clock_errors;
        if (g_profile) fprintf(stderr, "async_profile writer_pages=%" PRIu64 " csv_ns=%" PRIu64
            " csv_max_ns=%" PRIu64 " busy_deferrals=%" PRIu64 " waits=%" PRIu64
            " peak_events=%" PRIu64 " peak_batches=%" PRIu64 " peak_windows=%" PRIu64
            " worker_bytes=%zu\n", g_writer->writes, g_writer->write_ns, g_writer->max_write_ns,
            g_writer->deferred, g_writer->waits, g_writer->peak_events, g_writer->peak_batches,
            g_writer->peak_windows, sizeof(*g_writer));
        free(g_writer);
        g_writer = NULL;
    }
    uint64_t close_start = 0, close_end = 0;
    if (g_profile && cg_qnx_now(&close_start) != 0) g_ss.clock_errors++;
    if (log_open && !writer_hung) g_ss.log_close_ok = cg_log_close(&g_log, do_fsync) == 0;
    else g_ss.log_close_ok = 0;
    if (g_profile) {
        if (cg_qnx_now(&close_end) != 0 || close_end < close_start) g_ss.clock_errors++;
        else fprintf(stderr, "batch_profile core_ns=%" PRIu64 " handler_ns=%" PRIu64
            " replies=%" PRIu64 " reply_ns=%" PRIu64 " reply_max_ns=%" PRIu64
            " close_ns=%" PRIu64 "\n", g_core_total, g_handler_total,
            g_reply_count, g_reply_total, g_reply_max, close_end - close_start);
    }
    cg_server_summary_from_counters(&g_ss, &g_core.stats, &g_log);
    g_ss.config_mismatches = g_server.config_mismatches;
    g_ss.duplicate_requests = g_server.duplicate_requests;

    status = cg_server_status(&g_ss, &reasons);
    if (cg_path_join(path, sizeof(path), run_dir, "server_summary.json") != 0 ||
        cg_server_summary_write(&g_ss, path, do_fsync) != 0) {
        fprintf(stderr, "cg_monitor: cannot write server_summary.json\n");
        return 1;
    }
    printf("cg_monitor: %s (stop: %s) batches=%" PRIu64 " frames=%" PRIu64 " rejected=%" PRIu64
           " anomalies=%" PRIu64 " drain_max=%" PRIu64 "ns ticks=%" PRIu64 " late_ticks=%" PRIu64 "\n",
           status, stop_reason, g_core.stats.batches, g_core.stats.frames_received, g_core.stats.frames_rejected,
           g_core.stats.anomalies_total, g_ss.drain_ns_max, g_ticks.ticks, g_ticks.late);
    if (g_rs.enabled)
        printf("cg_monitor: ring: %" PRIu64 " attach(es), %" PRIu64 " requests, %" PRIu64 " doorbells (%" PRIu64
               " stray), %" PRIu64 " refused, %" PRIu64 " deliver errors, %" PRIu64 " dropped\n",
               g_rs.attaches, g_rs.requests, g_rs.doorbells, g_rs.stray_doorbells, g_rs.refused, g_rs.deliver_errors,
               g_rs.broken);
    for (size_t i = 0; i < reasons.n; ++i) fprintf(stderr, "cg_monitor: %s\n", reasons.items[i]);
    if (writer_hung) {
        /* exit() would flush every stdio stream, including the ones the blocked writer holds */
        (void)fflush(stdout);
        (void)fflush(stderr);
        _exit(1);
    }
    return strcmp(status, "COMPLETE") == 0 ? 0 : 1;
}
