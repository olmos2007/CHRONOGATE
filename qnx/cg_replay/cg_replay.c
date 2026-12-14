/* cg_replay - CHRONOGATE client process (QNX SDP 8.0). Built with SDP 8.0 and run on a QNX 8.0
 * x86_64 QEMU target on 2026-12-13 (docs/qnx_qemu_run.md).
 *
 * Since that first target run the session is driven by the portable client automaton
 * (cg_client_fsm, V3.3 stage C), the same one as the host simulator: the first run showed that
 * cg_replay still had its own loop and never recorded the automaton outcome, so both validators
 * (rightly) refused every QNX run as "COMPLETE with another automaton outcome".
 *
 * Finds the monitor by name (name_open, bounded retries on ENOENT), sends HELLO, then plays a
 * scenario in real time: SIMULATE (generated from the config) or REPLAY (-s scenario.csv).
 * Event times are rebased on this target's CLOCK_MONOTONIC at start and mapped into each source's
 * clock domain. Every offset is validated and every rebased time computed with checked arithmetic
 * BEFORE the first message is sent (audit P0-01).
 *
 * Catch-up batching (default; --no-catch-up turns it off): a frame is never sent before its send
 * instant, but when the client is behind its schedule (a slow target, an emulator, a long round trip)
 * every frame already due goes into the next message, up to max_batch, instead of one message per
 * instant (cg_batcher_next_due). Only the grouping into messages changes, never the order or the
 * content of the frames; the sample lifecycle keeps late but useful samples whatever the batch
 * boundaries (B2; split_fuzz checks 3,000 batch splits). On time, the batches are exactly those of
 * the plain schedule. How many frames a late batch may add is an AIMD window driven by the monitor's
 * backpressure (cg_catch_up_window_t): it doubles from 1 while batches are accepted and a BUSY reply
 * closes it, so a larger batch never keeps failing to fit a buffer that single frames still fit
 * (first QEMU run of the lost_candidate episode without the window: 534 BUSY 32-frame batches,
 * 6 dropped after the BUSY deadline).
 *
 * Bounded execution (audit P0-03):
 *   - every MsgSend() is preceded by TimerTimeout(CLOCK_MONOTONIC, SEND|REPLY, --ipc-timeout-ms);
 *   - a timeout or transport error ends the run as INCOMPLETE; the batch is NOT resent, because a
 *     timeout does not prove the server did not process it;
 *   - a batch is resent only after an explicit BUSY with accepted == rejected == 0, at most
 *     --retries times and never after --busy-deadline-ms; the pause before a retry doubles after
 *     every BUSY reply of the batch up to the configuration's tick (cg_busy_pause), so the retries
 *     cover the time the monitor needs to free buffer space;
 *   - the whole run has a deadline (--run-deadline-s); SIGINT/SIGTERM stop the run (INTERRUPTED)
 *     without any further control request - the monitor sees the disconnect pulse instead.
 *
 * Deadlines (Swiss-clock P0-06, cg_budget.h): one absolute run deadline and a deadline per phase
 * (connect, the BUSY retries of one batch, the control requests). Before every sleep, MsgSend,
 * retry and control request the time left is computed; the client never starts a sleep towards a
 * send time beyond the deadline and never gives an IPC call more than what is left. A failure to
 * read the clock or to sleep is an error of the run, never a zero measurement.
 * Limitation: the monitor's channel has _NTO_CHF_UNBLOCK (set by name_attach), so a timeout while
 * REPLY-blocked returns only after the monitor replies. A hung monitor is caught by the run
 * script's watchdog (scripts/run_qnx.sh), not here.
 *
 * Output in RUN_DIR: scenario.csv (what is sent), ipc.csv (one row per attempt), client_summary.json.
 * Exit code: 0 only if the client summary is COMPLETE.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "../common/cg_qnx_util.h"
#include "../common/cg_ring_qnx.h"
#include "cg_budget.h"
#include "cg_client.h"
#include "cg_client_fsm.h"
#include "cg_config.h"
#include "cg_dispatch.h"
#include "cg_protocol.h"
#include "cg_ring.h"
#include "cg_runio.h"
#include "cg_scenario.h"
#include "cg_sha256.h"
#include "cg_summary.h"
#include "cg_time.h"

#ifndef CG_TEST_RING_FAULT
#define CG_TEST_RING_FAULT 0 /* test builds only: corrupt the shared ring (cg_replay_ring_fault) */
#endif

#define START_DELAY_NS UINT64_C(100000000) /* first frame 100 ms after HELLO */
#define MS UINT64_C(1000000)

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

typedef struct {
    const char *config_path;
    const char *scenario_path;
    const char *run_dir;
    const char *run_id;
    uint64_t batch_period_ns;
    uint32_t max_batch;
    double   speed;          /* 1.0 = real time; 0 = as fast as possible (IPC benchmark only) */
    uint32_t retries;
    uint64_t retry_sleep_ns;
    uint64_t retry_sleep_max_ns; /* backoff cap; UINT64_MAX = the configuration's tick; 0 = fixed pause */
    cg_limit_t busy_deadline;   /* R32-01: LIMITED (N ms > 0) or UNLIMITED ("none"); 0 is refused */
    uint64_t ipc_timeout_ns;
    uint64_t run_deadline_ns; /* 0 = scenario duration / speed + 30 s */
    int      abort_on_busy;
    int      send_shutdown;
    uint32_t connect_retries;
    int      overwrite;
    int      do_fsync;
    int      catch_up;       /* paced runs: behind the schedule, send every due frame in one message */
    int      ring;           /* --transport ring: FRAME_BATCH through the monitor's shared ring */
} options_t;

static cg_client_summary_t g_cs;
static uint8_t g_digest[CG_DIGEST_BYTES];

static void usage(void)
{
    fprintf(stderr,
            "usage: cg_replay -c CONFIG -o RUN_DIR -r RUN_ID [options]\n"
            "  -s FILE                replay a scenario CSV (default: simulate from CONFIG)\n"
            "  -p MS                  batch period in ms (0 = each frame at its own time)\n"
            "  -b N                   max frames per batch (1..%u)\n"
            "  -x SPEED               time scale %.2f..%.0f, or 0 = flood (IPC benchmark only)\n"
            "  --no-catch-up          one batch per send instant even when behind the schedule\n"
            "                         (default: a late client sends every frame already due in one message)\n"
            "  --transport msg|ring   msg (default): every request by MsgSend; ring: FRAME_BATCH through a\n"
            "                         shared-memory ring with pulses (cg_monitor --shm-ring), control by MsgSend\n"
            "  --ipc-timeout-ms N     deadline of every MsgSend (default 2000)\n"
            "  --run-deadline-s N     deadline of the whole run (default: duration/speed + 30 s)\n"
            "  --retries N            BUSY retries per batch (default 20)\n"
            "  --retry-sleep-us N     pause before the first BUSY retry (default 1000)\n"
            "  --retry-sleep-max-us N the pause doubles after every BUSY reply of a batch up to N\n"
            "                         (default: the configuration's tick); 0 = the same pause every time\n"
            "  --busy-deadline-ms N   give up on a BUSY batch after N > 0 ms (default 1000);\n"
            "                         'none' = no BUSY time limit (only --retries); 0 is refused:\n"
            "                         use --retries 0 for no retries\n"
            "  --on-busy drop|abort   after the last retry (default drop: the run becomes INCOMPLETE)\n"
            "  --connect-retries N    name_open attempts on ENOENT, 100 ms apart (default 50)\n"
            "  --shutdown             send SHUTDOWN at the end (monitor built with DEMO_SHUTDOWN)\n"
            "  --overwrite --fsync\n",
            CG_MAX_BATCH, CG_SPEED_MIN, CG_SPEED_MAX);
}

static int parse_u64_arg(const char *s, uint64_t mult, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;
    if (s == NULL || *s < '0' || *s > '9') return -1;
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0') return -1;
    return cg_u64_mul((uint64_t)v, mult, out);
}

static int parse_args(int argc, char **argv, options_t *o)
{
    uint64_t v = 0;
    memset(o, 0, sizeof(*o));
    o->max_batch = CG_MAX_BATCH;
    o->speed = 1.0;
    o->retries = 20;
    o->retry_sleep_ns = MS;
    o->retry_sleep_max_ns = UINT64_MAX;
    o->busy_deadline = cg_limit_after(1000u * MS);
    o->ipc_timeout_ns = 2000u * MS;
    o->connect_retries = 50;
    o->catch_up = 1;
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "--shutdown") == 0) { o->send_shutdown = 1; continue; }
        if (strcmp(a, "--overwrite") == 0) { o->overwrite = 1; continue; }
        if (strcmp(a, "--fsync") == 0) { o->do_fsync = 1; continue; }
        if (strcmp(a, "--no-catch-up") == 0) { o->catch_up = 0; continue; }
        if (i + 1 >= argc) return -1;
        const char *val = argv[++i];
        if (strcmp(a, "-c") == 0) o->config_path = val;
        else if (strcmp(a, "-s") == 0) o->scenario_path = val;
        else if (strcmp(a, "-o") == 0) o->run_dir = val;
        else if (strcmp(a, "-r") == 0) o->run_id = val;
        else if (strcmp(a, "-p") == 0) { if (parse_u64_arg(val, MS, &o->batch_period_ns) != 0) return -1; }
        else if (strcmp(a, "-b") == 0) { if (parse_u64_arg(val, 1u, &v) != 0 || v == 0u || v > CG_MAX_BATCH) return -1; o->max_batch = (uint32_t)v; }
        else if (strcmp(a, "-x") == 0) { char *end = NULL; o->speed = strtod(val, &end); if (end == val || *end != '\0') return -1; }
        else if (strcmp(a, "--ipc-timeout-ms") == 0) { if (parse_u64_arg(val, MS, &o->ipc_timeout_ns) != 0 || o->ipc_timeout_ns == 0u) return -1; }
        else if (strcmp(a, "--run-deadline-s") == 0) { if (parse_u64_arg(val, 1000u * MS, &o->run_deadline_ns) != 0) return -1; }
        else if (strcmp(a, "--retries") == 0) { if (parse_u64_arg(val, 1u, &v) != 0 || v > 100000u) return -1; o->retries = (uint32_t)v; }
        else if (strcmp(a, "--retry-sleep-us") == 0) { if (parse_u64_arg(val, 1000u, &o->retry_sleep_ns) != 0) return -1; }
        else if (strcmp(a, "--retry-sleep-max-us") == 0) {
            if (parse_u64_arg(val, 1000u, &o->retry_sleep_max_ns) != 0 || o->retry_sleep_max_ns == UINT64_MAX) return -1;
        }
        else if (strcmp(a, "--busy-deadline-ms") == 0) {
            if (strcmp(val, "none") == 0) o->busy_deadline = cg_limit_unlimited();
            else if (parse_u64_arg(val, MS, &v) != 0 || v == 0u) return -1; /* R32-01: no ambiguous 0 */
            else o->busy_deadline = cg_limit_after(v);
        }
        else if (strcmp(a, "--connect-retries") == 0) { if (parse_u64_arg(val, 1u, &v) != 0 || v > 100000u) return -1; o->connect_retries = (uint32_t)v; }
        else if (strcmp(a, "--on-busy") == 0) {
            if (strcmp(val, "abort") == 0) o->abort_on_busy = 1;
            else if (strcmp(val, "drop") != 0) return -1;
        }
        else if (strcmp(a, "--transport") == 0) {
            if (strcmp(val, "ring") == 0) o->ring = 1;
            else if (strcmp(val, "msg") != 0) return -1;
        } else return -1;
    }
    if (o->config_path == NULL || o->run_dir == NULL || o->run_id == NULL) return -1;
    if (!cg_speed_valid(o->speed)) return -1;
    return 0;
}

/* Adapters of the portable client automaton (cg_client_fsm, V3.3 stage C) on QNX message passing.
 * The automaton takes every decision (deadlines, BUSY retries, unknown outcomes, FLUSH/STATS,
 * skipped and failed operations); these functions only move bytes and read the clock. */
typedef struct {
    const options_t *o;
    const cg_config_t *cfg;
    const cg_scenario_frame_t *frames;
    size_t count;
    cg_batcher_t batcher;
    int batcher_ready;
    uint32_t server_max_batch;   /* from HELLO_ACK; 0 until then */
    uint64_t t0;
    int coid;
    FILE *log;
    uint64_t last_send_offset;   /* unscaled offset of the current batch, for ipc.csv */
    uint64_t catch_up_batches;   /* batches that took frames only because the client was late */
    uint64_t catch_up_frames;    /* frames those batches took beyond the plain schedule */
    cg_catch_up_window_t window; /* backpressure window: how many frames a late batch may add */
    /* --transport ring */
    int ring_state;              /* 0 not attached, 1 attached, -1 failed or abandoned: no more ring calls */
    int ring_chid;               /* private channel that receives the monitor's "reply ready" pulse */
    int ring_self_coid;
    cg_ring_t *ring;
    size_t ring_bytes;
    cg_ring_producer_t prod;
    uint64_t ring_calls;
    uint64_t ring_wakeups;
} qnx_client_t;

/* (now - t0) * speed: the instant of the scenario the client has reached (the inverse of cg_scale_offset). */
static int scenario_offset_at(uint64_t t0, uint64_t now, double speed, uint64_t *out)
{
    double q;
    const uint64_t elapsed = now > t0 ? now - t0 : 0u;
    if (speed == 1.0) { *out = elapsed; return 0; }
    q = (double)elapsed * speed;
    if (!(q >= 0.0) || q >= 1.8e19) return -1;
    *out = (uint64_t)q;
    return 0;
}

static int qc_now(void *ctx, uint64_t *now_ns)
{
    (void)ctx;
    return cg_qnx_now(now_ns) == 0 ? 0 : -1;
}

static int qc_sleep_until(void *ctx, uint64_t target_ns)
{
    int e;
    (void)ctx;
    while ((e = cg_qnx_sleep_until(target_ns)) == EINTR && !g_stop) { }
    if (g_stop) return 0;   /* the automaton checks stop_requested before its next step */
    if (e != 0) fprintf(stderr, "cg_replay: clock_nanosleep: %s\n", strerror(e));
    return e == 0 ? 0 : -1;
}

/* name_open itself is not covered by TimerTimeout (several kernel calls): a monitor that never
 * answers the connect is caught by the supervisor's watchdog (target test T27). */
static cg_io_result_t qc_connect(void *ctx, uint64_t timeout_ns)
{
    qnx_client_t *q = (qnx_client_t *)ctx;
    (void)timeout_ns;
    q->coid = name_open(q->cfg->service_name, 0);
    if (q->coid != -1) return CG_IO_OK;
    if (errno == ENOENT) return CG_IO_NOT_FOUND;
    fprintf(stderr, "cg_replay: name_open(%s): %s\n", q->cfg->service_name, strerror(errno));
    return CG_IO_TRANSPORT;
}

static int ipc_call(int coid, const void *req, size_t req_len, void *rep, size_t rep_cap,
                    uint64_t timeout_ns, size_t *rep_len);

/* RING_ATTACH: a private channel for the "reply ready" pulse, the event registered for the monitor's
 * connection only, then the monitor's anonymous shared object opened by the handle it made for our
 * pid. Returns 0 or an errno value. */
static int ring_attach(qnx_client_t *q, uint64_t timeout_ns)
{
    cg_ring_attach_msg_t m;
    cg_ring_attach_reply_t rep;
    size_t rl = 0;
    void *p;
    int fd;
    int e;
    q->ring_chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (q->ring_chid == -1) return errno;
    q->ring_self_coid = ConnectAttach(0, 0, q->ring_chid, _NTO_SIDE_CHANNEL, 0);
    if (q->ring_self_coid == -1) return errno;
    memset(&m, 0, sizeof(m));
    m.message_type = CG_MSG_RING_ATTACH;
    m.version = CG_RING_ATTACH_VERSION;
    m.magic = CG_WIRE_MAGIC;
    m.total_bytes = (uint32_t)sizeof(m);
    SIGEV_PULSE_INIT(&m.event, q->ring_self_coid, SIGEV_PULSE_PRIO_INHERIT, CG_PULSE_CODE_RING_DONE, 0);
    if (MsgRegisterEvent(&m.event, q->coid) == -1) return errno;
    e = ipc_call(q->coid, &m, sizeof(m), &rep, sizeof(rep), timeout_ns, &rl);
    if (e != 0) return e;
    if (rl != sizeof(rep) || rep.message_type != CG_REPLY_RING_ATTACH || rep.version != CG_RING_ATTACH_VERSION ||
        rep.status != 0u || rep.slots != CG_RING_SLOTS || rep.bytes < sizeof(cg_ring_t) || rep.bytes > (1u << 20))
        return EBADMSG;
    fd = shm_open_handle((shm_handle_t)rep.handle, O_RDWR);
    if (fd == -1) return errno;
    p = mmap(NULL, (size_t)rep.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    e = errno;
    (void)close(fd);
    if (p == MAP_FAILED) return e;
    if (cg_ring_check_header((const cg_ring_t *)p, (size_t)rep.bytes) != 0) {
        (void)munmap(p, (size_t)rep.bytes);
        return EBADMSG;
    }
    q->ring = (cg_ring_t *)p;
    q->ring_bytes = (size_t)rep.bytes;
    cg_ring_producer_init(&q->prod);
    printf("cg_replay: transport ring: %zu bytes, %u slots, doorbell pulses both ways\n", q->ring_bytes, CG_RING_SLOTS);
    fflush(stdout);
    return 0;
}

/* One request through the ring, with the same contract as ipc_call: 0 and the reply, or an errno
 * value (ETIMEDOUT: the outcome is unknown, the request may have been served). */
static int ring_call(qnx_client_t *q, const void *req, size_t req_len, void *rep, size_t rep_cap,
                     uint64_t timeout_ns, size_t *rep_len)
{
    uint64_t start = 0;
    uint64_t ticket = 0;
    int refused = 0;
    int e;
    memset(rep, 0, rep_cap);
    *rep_len = 0;
    if (q->ring_state < 0) return EIO;
    if (cg_qnx_now(&start) != 0) return EIO;
    if (q->ring_state == 0) {
        e = ring_attach(q, timeout_ns);
        if (e != 0) {
            fprintf(stderr, "cg_replay: RING_ATTACH: %s (is cg_monitor running with --shm-ring?)\n", strerror(e));
            q->ring_state = -1;
            return e;
        }
        q->ring_state = 1;
    }
    e = cg_ring_post(q->ring, &q->prod, req, req_len, &ticket);
    if (e != 0) return e == EAGAIN ? EBUSY : e;
    q->ring_calls++;
#if CG_TEST_RING_FAULT
    /* test build only (make -C qnx tests): from the 10th batch on, claim more requests than the ring
     * holds. The monitor must drop the ring and keep serving; this run then ends INCOMPLETE. */
    if (ticket == 9u) __atomic_store_n(&q->ring->posted, q->prod.next + 2u * CG_RING_SLOTS, __ATOMIC_RELEASE);
#endif
    if (MsgSendPulse(q->coid, -1, CG_PULSE_CODE_RING, (long)(ticket & 0x7fffffffu)) == -1) {
        e = errno;
        q->ring_state = -1;
        return e;
    }
    for (;;) {
        struct _pulse pl;
        uint64_t now = 0;
        uint64_t left;
        e = cg_ring_poll_reply(q->ring, &q->prod, ticket, rep, rep_cap, rep_len, &refused);
        if (e == 0) return refused;                 /* refused: the monitor's errno, as with MsgError */
        if (e != EAGAIN) { q->ring_state = -1; return e == EPROTO ? EBADMSG : e; }
        if (cg_qnx_now(&now) != 0) return EIO;
        if (now - start >= timeout_ns) { q->ring_state = -1; return ETIMEDOUT; } /* never reuse a ticket in doubt */
        left = timeout_ns - (now - start);
        if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &left, NULL) == -1) return errno;
        if (MsgReceivePulse(q->ring_chid, &pl, sizeof(pl), NULL) == -1) {
            if (errno == ETIMEDOUT) continue;       /* one last look at the ring, then the deadline */
            if (errno == EINTR) { if (g_stop) return EINTR; continue; }
            return errno;
        }
        q->ring_wakeups++;
    }
}

static cg_io_result_t qc_call(void *ctx, const void *req, size_t req_len, void *rep, size_t rep_cap,
                              uint64_t timeout_ns, size_t *rep_len)
{
    qnx_client_t *q = (qnx_client_t *)ctx;
    cg_message_header_wire_t hd;
    int e;
    memcpy(&hd, req, sizeof(hd));
    if (q->o->ring && hd.message_type == CG_MSG_FRAME_BATCH)
        e = ring_call(q, req, req_len, rep, rep_cap, timeout_ns, rep_len);
    else
        e = ipc_call(q->coid, req, req_len, rep, rep_cap, timeout_ns, rep_len);
    if (e == 0) {
        if (hd.message_type == CG_MSG_HELLO && *rep_len >= sizeof(cg_hello_ack_wire_t)) {
            const cg_hello_ack_wire_t *ack = (const cg_hello_ack_wire_t *)rep;
            q->server_max_batch = ack->max_batch;
        }
        if (hd.message_type == CG_MSG_FRAME_BATCH && *rep_len >= sizeof(cg_batch_ack_wire_t)) {
            /* only the window reads the status here; the automaton checks the whole reply */
            const cg_batch_ack_wire_t *ack = (const cg_batch_ack_wire_t *)rep;
            if (ack->header.message_type == CG_REPLY_BATCH_ACK)
                cg_catch_up_on_reply(&q->window, ack->header.status == CG_STATUS_BUSY);
        }
        return CG_IO_OK;
    }
    fprintf(stderr, "cg_replay: MsgSend(0x%04x): %s\n", (unsigned)hd.message_type, strerror(e));
    /* SEND and REPLY timeouts are both armed: either way the request may have been executed */
    return e == ETIMEDOUT ? CG_IO_REPLY_TIMEOUT : CG_IO_TRANSPORT;
}

static int qc_next_batch(void *ctx, cg_frame_batch_wire_t *msg, uint32_t *n, uint64_t *send_offset_ns)
{
    qnx_client_t *q = (qnx_client_t *)ctx;
    const cg_scenario_frame_t *picked[CG_MAX_BATCH];
    size_t k = 0;
    uint64_t offset = 0;
    cg_batch_status_t st;
    if (!q->batcher_ready) {
        uint32_t mb = q->o->max_batch;
        if (q->server_max_batch != 0u && mb > q->server_max_batch) mb = q->server_max_batch;
        if (cg_batcher_init(&q->batcher, q->frames, q->count, q->o->batch_period_ns, mb) != 0) {
            fprintf(stderr, "cg_replay: bad batch options\n");
            return -1;
        }
        q->batcher_ready = 1;
        cg_catch_up_init(&q->window, mb);
        printf("cg_replay: connected, max_batch %" PRIu32 ", %zu frames to send\n", mb, q->count);
        fflush(stdout);
    }
    if (q->o->catch_up && q->o->speed > 0.0) {
        /* where the client is now, on the scenario's time scale; without a clock, plain batching */
        uint64_t now = 0, now_offset = 0;
        size_t extra = 0;
        if (cg_qnx_now(&now) == 0 && scenario_offset_at(q->t0, now, q->o->speed, &now_offset) == 0) {
            st = cg_batcher_next_due(&q->batcher, now_offset, q->window.window, &offset, picked, CG_MAX_BATCH, &k,
                                     &extra);
            if (st == CG_BATCH_READY && extra > 0u) {
                q->catch_up_batches++;
                q->catch_up_frames += extra;
            }
        } else {
            st = cg_batcher_next(&q->batcher, &offset, picked, CG_MAX_BATCH, &k);
        }
    } else {
        st = cg_batcher_next(&q->batcher, &offset, picked, CG_MAX_BATCH, &k);
    }
    if (st == CG_BATCH_EOF) return 0;
    if (st != CG_BATCH_READY) { fprintf(stderr, "cg_replay: batcher error\n"); return -1; }
    for (size_t i = 0; i < k; ++i) {
        uint64_t common = 0;
        if (cg_rebase_signed(q->t0, picked[i]->capture_offset_ns, q->o->speed, &common) != 0 ||
            cg_build_wire_frame(q->cfg, picked[i], common, &msg->frames[i]) != 0) {
            fprintf(stderr, "cg_replay: cannot build a frame for source %" PRIu32 "\n", picked[i]->source_id);
            return -1;
        }
    }
    q->last_send_offset = offset;
    /* the automaton sends at schedule_origin + offset: give it the offset on this run's time scale */
    if (q->o->speed > 0.0) {
        if (cg_scale_offset(offset, q->o->speed, send_offset_ns) != 0) {
            fprintf(stderr, "cg_replay: send time not representable\n");
            return -1;
        }
    } else {
        *send_offset_ns = 0;
    }
    *n = (uint32_t)k;
    return 1;
}

/* one ipc.csv row per attempt (status -1: no reply; -2: the clock failed around the attempt) */
static void qc_on_attempt(void *ctx, const cg_client_attempt_t *a)
{
    qnx_client_t *q = (qnx_client_t *)ctx;
    const cg_batch_ack_wire_t *ack = a->ack;
    if (q->log == NULL) return;
    if (fprintf(q->log, "%s,%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                ",%u,%u,%u\n",
                q->o->run_id, a->request_id, a->frames, a->attempt,
                g_cs.clock_errors != 0u ? -2 : (ack != NULL ? (int)ack->header.status : -1), q->last_send_offset,
                a->end_ns >= a->start_ns ? a->end_ns - a->start_ns : 0u, ack != NULL ? ack->core_processing_ns : 0u,
                ack != NULL ? ack->server_receive_ns : 0u, ack != NULL ? ack->accepted_frames : 0u,
                ack != NULL ? ack->rejected_frames : 0u, ack != NULL ? ack->queue_depth : 0u) < 0) {
        g_cs.ipc_log_ok = 0;
    }
}

static int qc_stop_requested(void *ctx)
{
    (void)ctx;
    return g_stop != 0;
}

/* One bounded request/reply. Returns 0 and the reply length, or the errno of the failure. */
static int ipc_call(int coid, const void *req, size_t req_len, void *rep, size_t rep_cap,
                    uint64_t timeout_ns, size_t *rep_len)
{
    uint64_t t = timeout_ns;
    long rc;
    memset(rep, 0, rep_cap); /* never read stale bytes from an earlier reply */
    *rep_len = 0;
    if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &t, NULL) == -1) return errno;
    rc = MsgSend(coid, req, req_len, rep, rep_cap);
    if (rc == -1) return errno;
    if (rc < 0 || (uint64_t)rc > (uint64_t)rep_cap) return EBADMSG; /* length contract violated */
    *rep_len = (size_t)rc;
    return 0;
}

static void count_ipc_failure(int e)
{
    if (e == ETIMEDOUT) g_cs.ipc_timeouts++;
    else if (e == EINTR && g_stop) g_cs.interrupted = 1;
    else if (e == EBADMSG) g_cs.protocol_errors++;
    else g_cs.ipc_errors++;
}

/* Control request with a header-only body; fills `rep` and returns the ack kind, or -1. */
static int control(int coid, uint16_t type, void *rep, size_t rep_cap, uint64_t timeout_ns, size_t *rep_len)
{
    cg_control_msg_wire_t m;
    int e;
    cg_build_request_header(&m.header, type, sizeof(m), 0, 0);
    e = ipc_call(coid, &m, sizeof(m), rep, rep_cap, timeout_ns, rep_len);
    if (e != 0) {
        fprintf(stderr, "cg_replay: MsgSend(0x%04x): %s\n", type, strerror(e));
        count_ipc_failure(e);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    options_t o;
    cg_config_t cfg;
    char err[512];
    char path[600];
    cg_scenario_frame_t *frames = NULL;
    size_t cap;
    size_t count = 0;
    cg_scenario_bounds_t bounds;
    int coid = -1;
    FILE *log = NULL;
    uint64_t t0 = 0;
    uint64_t now = 0;
    uint64_t run_deadline = 0;
    uint64_t scaled = 0;
    int rc = 1;
    struct sigaction sa;
    const char *status;
    cg_reasons_t reasons;

    if (parse_args(argc, argv, &o) != 0) { usage(); return 2; }
    if (!cg_run_id_valid(o.run_id)) { fprintf(stderr, "cg_replay: run id must be 1..63 characters of [A-Za-z0-9._-]\n"); return 2; }
    memset(&g_cs, 0, sizeof(g_cs));
    g_cs.run_id = o.run_id;
    g_cs.mode = "qnx";
    g_cs.startup_error = 1; /* cleared once the run really starts */

    if (cg_config_load(o.config_path, &cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_replay: config: %s\n", err);
        goto summary;
    }
    /* The strict overflow policy must not silently discard a BUSY batch and continue. */
    if (cfg.overflow_policy == CG_OVERFLOW_STRICT_BACKPRESSURE) o.abort_on_busy = 1;
    if (cg_sha256_file(o.config_path, g_cs.config_sha256, NULL) != 0) goto summary;
    cg_config_digest(&cfg, g_digest);              /* P0-10: sent in HELLO, checked in HELLO_ACK */
    cg_sha256_hex(g_digest, g_cs.config_digest);

    cap = cg_scenario_capacity_needed(&cfg);
    if (cap < 200000u) cap = 200000u;
    frames = (cg_scenario_frame_t *)calloc(cap, sizeof(*frames)); /* start-up only */
    if (frames == NULL) { fprintf(stderr, "cg_replay: out of memory\n"); goto summary; }
    if (o.scenario_path != NULL) {
        FILE *fp = fopen(o.scenario_path, "r");
        int bad;
        if (fp == NULL) { fprintf(stderr, "cg_replay: %s: %s\n", o.scenario_path, strerror(errno)); goto summary; }
        bad = cg_scenario_read_csv(fp, frames, cap, &count, err, sizeof(err));
        (void)fclose(fp);
        if (bad != 0) { fprintf(stderr, "cg_replay: %s: %s\n", o.scenario_path, err); goto summary; }
    } else if (cg_scenario_generate(&cfg, frames, cap, &count) != 0) {
        fprintf(stderr, "cg_replay: scenario generation failed\n");
        goto summary;
    }
    if (cg_scenario_validate(&cfg, frames, count, &bounds, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_replay: scenario: %s\n", err);
        goto summary;
    }
    g_cs.frames_planned = count;

    /* run artefacts: never replace an earlier run's files silently */
    if (cg_path_join(path, sizeof(path), o.run_dir, "scenario.csv") != 0 ||
        cg_check_new_file(path, o.overwrite, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_replay: %s\n", err);
        goto summary;
    }
    {
        FILE *fp = fopen(path, "w");
        int bad = fp == NULL || cg_scenario_write_csv(fp, frames, count) != 0;
        if (fp != NULL && fclose(fp) != 0) bad = 1;
        if (bad || cg_sha256_file(path, g_cs.scenario_sha256, NULL) != 0) {
            fprintf(stderr, "cg_replay: cannot write %s (does RUN_DIR exist? cg_monitor creates it)\n", path);
            goto summary;
        }
    }
    if (cg_path_join(path, sizeof(path), o.run_dir, "ipc.csv") != 0 ||
        cg_check_new_file(path, o.overwrite, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_replay: %s\n", err);
        goto summary;
    }
    log = fopen(path, "w");
    if (log == NULL || fputs("run_id,request_id,frames,attempt,status,send_offset_ns,round_trip_ns,"
                             "server_core_ns,server_receive_ns,accepted,rejected,queue_depth\n", log) < 0) {
        fprintf(stderr, "cg_replay: cannot write %s\n", path);
        goto summary;
    }
    g_cs.ipc_log_ok = 1;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    if (sigemptyset(&sa.sa_mask) != 0 || sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
        fprintf(stderr, "cg_replay: sigaction: %s\n", strerror(errno));
        goto summary;
    }
    if (cg_qnx_now(&now) != 0) { fprintf(stderr, "cg_replay: CLOCK_MONOTONIC unavailable\n"); goto summary; }

    /* P0-01: rebase every time on this target's clock BEFORE connecting */
    if (cg_u64_add(now, START_DELAY_NS, &t0) != 0 ||
        cg_scale_offset(bounds.max_send_offset_ns, o.speed, &scaled) != 0 ||
        cg_u64_add(t0, scaled, &run_deadline) != 0) {
        fprintf(stderr, "cg_replay: send_offset range not representable on this target\n");
        goto summary;
    }
    {
        uint64_t probe;
        if (cg_rebase_signed(t0, bounds.min_capture_offset_ns, o.speed, &probe) != 0 ||
            cg_rebase_signed(t0, bounds.max_capture_offset_ns, o.speed, &probe) != 0) {
            fprintf(stderr, "cg_replay: capture_offset %" PRId64 " ns lies before this target's monotonic epoch\n",
                    bounds.min_capture_offset_ns);
            goto summary;
        }
    }
    if (o.run_deadline_ns != 0u) {
        if (cg_u64_add(now, o.run_deadline_ns, &run_deadline) != 0) goto summary;
    } else if (cg_u64_add(run_deadline, 30000u * MS, &run_deadline) != 0) {
        goto summary;
    }
    g_cs.startup_error = 0;
    {
        /* P0-03: BUSY lasts at most one group timeout + one tick once the buffered samples have
         * waited; a shorter BUSY budget would give up on batches the monitor is about to accept */
        uint64_t need = 0;
        uint64_t cover;
        if (o.retry_sleep_max_ns == UINT64_MAX) o.retry_sleep_max_ns = cfg.tick_ns;
        for (uint32_t g = 0; g < cfg.group_count; ++g) if (cfg.groups[g].timeout_ns > need) need = cfg.groups[g].timeout_ns;
        if (cg_u64_add(need, cfg.tick_ns, &need) == 0 && o.busy_deadline.kind == CG_LIMIT_LIMITED &&
            o.busy_deadline.ns < need) {
            fprintf(stderr, "cg_replay: warning: --busy-deadline-ms %" PRIu64 " is below group timeout + tick (%" PRIu64
                    " ms); BUSY batches may be dropped before the monitor can take them\n",
                    o.busy_deadline.ns / MS, need / MS);
        }
        /* The retries must be able to wait that long too. The monitor frees buffer space on its
         * tick, so with a fixed 1 ms pause 20 retries wait 20 ms against a 50 ms tick: the QEMU runs
         * of lost_candidate came within 3 attempts of the limit with one frame per batch and
         * dropped a batch once catch-up made the client reach a full buffer more often. With the
         * default backoff (1 ms doubling up to the tick) 20 retries wait 763 ms. */
        cover = cg_busy_cover(o.retry_sleep_ns, o.retry_sleep_max_ns, o.retries);
        if (cover < need && o.retries > 0u) {
            fprintf(stderr, "cg_replay: warning: %" PRIu32 " BUSY retries wait %" PRIu64 " ms in all, below group timeout"
                    " + tick (%" PRIu64 " ms); BUSY batches may be dropped before the monitor can take them\n",
                    o.retries, cover / MS, need / MS);
        }
    }
    {
        /* V3.3 stage C on the target: the same portable automaton (cg_client_fsm) as the host
         * simulator decides connect, HELLO, pacing, BUSY retries, unknown outcomes, FLUSH and STATS;
         * the adapters above only move bytes over QNX message passing and read CLOCK_MONOTONIC. */
        static qnx_client_t qc;   /* static: the batcher holds the frame cursor for the whole run */
        cg_client_t client;
        cg_client_params_t p;
        cg_client_io_t io;
        cg_client_outcome_t out;
        memset(&qc, 0, sizeof(qc));
        qc.o = &o;
        qc.cfg = &cfg;
        qc.frames = frames;
        qc.count = count;
        qc.t0 = t0;
        qc.coid = -1;
        qc.log = log;
        memset(&p, 0, sizeof(p));
        p.run_deadline_ns = run_deadline;
        p.schedule_origin_ns = t0;
        p.paced = o.speed > 0.0;
        p.connect_attempts = o.connect_retries > 0u ? o.connect_retries : 1u;
        p.connect_pause_ns = 100u * MS;
        p.ipc_timeout_ns = o.ipc_timeout_ns;
        p.busy_limit = o.busy_deadline;
        p.retries = o.retries;
        p.retry_pause_ns = o.retry_sleep_ns;
        p.retry_pause_max_ns = o.retry_sleep_max_ns;
        p.stop_on_busy = o.abort_on_busy;
        p.control_limit_ns = o.ipc_timeout_ns > UINT64_MAX / 3u ? UINT64_MAX : 3u * o.ipc_timeout_ns;
        p.config_digest = g_digest;
        memset(&io, 0, sizeof(io));
        io.ctx = &qc;
        io.now = qc_now;
        io.sleep_until = qc_sleep_until;
        io.connect = qc_connect;
        io.call = qc_call;
        io.next_batch = qc_next_batch;
        io.on_attempt = qc_on_attempt;
        io.stop_requested = qc_stop_requested;
        out = cg_client_run(&client, &g_cs, &p, &io);
        coid = qc.coid;
        if (out == CG_OUT_CONNECT_FAILED && !g_cs.connected)
            fprintf(stderr, "cg_replay: monitor '%s' not found (is cg_monitor running?)\n", cfg.service_name);
        if (client.why[0] != '\0' && (out == CG_OUT_PROTOCOL_ERROR || out == CG_OUT_HELLO_FAILED))
            fprintf(stderr, "cg_replay: %s\n", client.why);
        if (g_cs.flush_ok)
            printf("cg_replay: FLUSH windows_closed=%" PRIu64 " logs_drained=%d\n", g_cs.flush_windows_closed,
                   g_cs.flush_logs_drained);
        printf("cg_replay: automaton outcome %s after %" PRIu32 " state entries\n", cg_client_outcome_name(out),
               client.trace_len);
        printf("cg_replay: catch-up %s: %" PRIu64 " late batches carried %" PRIu64 " frames ahead of the plain schedule;"
               " %" PRIu64 " BUSY replies closed the window, final window %" PRIu32 "\n",
               o.catch_up && o.speed > 0.0 ? "on" : "off", qc.catch_up_batches, qc.catch_up_frames, qc.window.busy,
               qc.window.window);
        if (o.ring)
            printf("cg_replay: transport ring: %" PRIu64 " batch requests through the ring, %" PRIu64
                   " reply pulses%s\n", qc.ring_calls, qc.ring_wakeups, qc.ring_state < 0 ? ", ring abandoned" : "");
        if (out == CG_OUT_COMPLETE && o.send_shutdown && !g_stop) {
            cg_shutdown_ack_wire_t sd;
            size_t len = 0;
            char why[96];
            if (control(coid, CG_MSG_SHUTDOWN, &sd, sizeof(sd), o.ipc_timeout_ns, &len) == 0) {
                const cg_ack_kind_t k = cg_check_shutdown_ack(&sd, len, why, sizeof(why));
                if (k == CG_ACK_INVALID) g_cs.protocol_errors++;
                printf("cg_replay: SHUTDOWN %s\n", k == CG_ACK_OK ? "accepted" : why);
            }
        }
    }
    if (g_stop) g_cs.interrupted = 1;

summary:
    if (coid != -1) (void)name_close(coid);
    if (log != NULL && fclose(log) != 0) g_cs.ipc_log_ok = 0;
    status = cg_client_status(&g_cs, &reasons);
    if (o.run_dir != NULL && cg_path_join(path, sizeof(path), o.run_dir, "client_summary.json") == 0 &&
        cg_client_summary_write(&g_cs, path, o.do_fsync) == 0) {
        rc = strcmp(status, "COMPLETE") == 0 ? 0 : 1;
    } else {
        fprintf(stderr, "cg_replay: cannot write client_summary.json\n");
        rc = 1;
    }
    printf("cg_replay: %s sent %" PRIu64 "/%" PRIu64 " frames in %" PRIu64 " batches (%" PRIu64
           " attempts, %" PRIu64 " BUSY replies, %" PRIu64 " retries, %" PRIu64 " dropped)\n",
           status, g_cs.frames_sent, g_cs.frames_planned, g_cs.batches, g_cs.batch_attempts,
           g_cs.busy_replies, g_cs.retry_attempts, g_cs.dropped_batches);
    for (size_t i = 0; i < reasons.n; ++i) fprintf(stderr, "cg_replay: %s\n", reasons.items[i]);
    free(frames);
    return rc;
}
