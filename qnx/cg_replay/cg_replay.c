/* cg_replay - CHRONOGATE client process (QNX SDP 8.0). NOT built or run on a target yet.
 *
 * Finds the monitor by name (name_open, bounded retries on ENOENT), sends HELLO, then plays a
 * scenario in real time: SIMULATE (generated from the config) or REPLAY (-s scenario.csv).
 * Event times are rebased on this target's CLOCK_MONOTONIC at start and mapped into each source's
 * clock domain. Every offset is validated and every rebased time computed with checked arithmetic
 * BEFORE the first message is sent (audit P0-01).
 *
 * Bounded execution (audit P0-03):
 *   - every MsgSend() is preceded by TimerTimeout(CLOCK_MONOTONIC, SEND|REPLY, --ipc-timeout-ms);
 *   - a timeout or transport error ends the run as INCOMPLETE; the batch is NOT resent, because a
 *     timeout does not prove the server did not process it;
 *   - a batch is resent only after an explicit BUSY with accepted == rejected == 0, at most
 *     --retries times and never after --busy-deadline-ms;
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
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>

#include "../common/cg_qnx_util.h"
#include "cg_budget.h"
#include "cg_client.h"
#include "cg_config.h"
#include "cg_dispatch.h"
#include "cg_protocol.h"
#include "cg_runio.h"
#include "cg_scenario.h"
#include "cg_sha256.h"
#include "cg_summary.h"
#include "cg_time.h"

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
    cg_limit_t busy_deadline;   /* R32-01: LIMITED (N ms > 0) or UNLIMITED ("none"); 0 is refused */
    uint64_t ipc_timeout_ns;
    uint64_t run_deadline_ns; /* 0 = scenario duration / speed + 30 s */
    int      abort_on_busy;
    int      send_shutdown;
    uint32_t connect_retries;
    int      overwrite;
    int      do_fsync;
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
            "  --ipc-timeout-ms N     deadline of every MsgSend (default 2000)\n"
            "  --run-deadline-s N     deadline of the whole run (default: duration/speed + 30 s)\n"
            "  --retries N            BUSY retries per batch (default 20)\n"
            "  --retry-sleep-us N     pause between BUSY retries (default 1000)\n"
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
    o->busy_deadline = cg_limit_after(1000u * MS);
    o->ipc_timeout_ns = 2000u * MS;
    o->connect_retries = 50;
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "--shutdown") == 0) { o->send_shutdown = 1; continue; }
        if (strcmp(a, "--overwrite") == 0) { o->overwrite = 1; continue; }
        if (strcmp(a, "--fsync") == 0) { o->do_fsync = 1; continue; }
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
        else if (strcmp(a, "--busy-deadline-ms") == 0) {
            if (strcmp(val, "none") == 0) o->busy_deadline = cg_limit_unlimited();
            else if (parse_u64_arg(val, MS, &v) != 0 || v == 0u) return -1; /* R32-01: no ambiguous 0 */
            else o->busy_deadline = cg_limit_after(v);
        }
        else if (strcmp(a, "--connect-retries") == 0) { if (parse_u64_arg(val, 1u, &v) != 0 || v > 100000u) return -1; o->connect_retries = (uint32_t)v; }
        else if (strcmp(a, "--on-busy") == 0) {
            if (strcmp(val, "abort") == 0) o->abort_on_busy = 1;
            else if (strcmp(val, "drop") != 0) return -1;
        } else return -1;
    }
    if (o->config_path == NULL || o->run_dir == NULL || o->run_id == NULL) return -1;
    if (!cg_speed_valid(o->speed)) return -1;
    return 0;
}

static int connect_monitor(const char *name, uint32_t attempts, const cg_budget_t *budget)
{
    for (uint32_t i = 0; i < attempts && !g_stop; ++i) {
        uint64_t now = 0;
        uint64_t pause = 0;
        if (cg_qnx_now(&now) != 0) { g_cs.clock_errors++; return -1; }
        if (cg_budget_clip(budget, now, 100u * MS, &pause) != CG_BUDGET_OK) {
            g_cs.deadline_exceeded = 1;
            fprintf(stderr, "cg_replay: run deadline reached while looking for the monitor\n");
            return -1;
        }
        /* name_open itself is not covered by TimerTimeout (several kernel calls): a monitor that
         * never answers the connect is caught by the supervisor's watchdog (target test T27) */
        const int coid = name_open(name, 0);
        if (coid != -1) return coid;
        if (errno != ENOENT) {
            fprintf(stderr, "cg_replay: name_open(%s): %s\n", name, strerror(errno));
            return -1;
        }
        if (cg_qnx_sleep_ns(pause) != 0 && !g_stop) { g_cs.clock_errors++; return -1; }
    }
    fprintf(stderr, "cg_replay: monitor '%s' not found (is cg_monitor running?)\n", name);
    return -1;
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

/* control() limited by the budget: -1 (and deadline_exceeded) if nothing is left */
static int control_bounded(int coid, const cg_budget_t *budget, uint16_t type, void *rep, size_t rep_cap,
                           uint64_t ipc_timeout_ns, size_t *rep_len)
{
    uint64_t now = 0;
    uint64_t tmo = 0;
    if (cg_qnx_now(&now) != 0) { g_cs.clock_errors++; return -1; }
    if (cg_budget_ipc(budget, now, ipc_timeout_ns, &tmo) != CG_BUDGET_OK) {
        g_cs.deadline_exceeded = 1;
        fprintf(stderr, "cg_replay: no time left for request 0x%04x\n", type);
        return -1;
    }
    return control(coid, type, rep, rep_cap, tmo, rep_len);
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
    cg_batcher_t batcher;
    uint64_t t0 = 0;
    uint64_t now = 0;
    uint64_t run_deadline = 0;
    uint64_t scaled = 0;
    uint64_t ipc_tmo = 0;
    cg_budget_t budget;
    int stop_run = 0;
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
    cg_budget_init(&budget, run_deadline);
    {
        /* P0-03: BUSY lasts at most one group timeout + one tick once the buffered samples have
         * waited; a shorter BUSY budget would give up on batches the monitor is about to accept */
        uint64_t need = 0;
        for (uint32_t g = 0; g < cfg.group_count; ++g) if (cfg.groups[g].timeout_ns > need) need = cfg.groups[g].timeout_ns;
        if (cg_u64_add(need, cfg.tick_ns, &need) == 0 && o.busy_deadline.kind == CG_LIMIT_LIMITED &&
            o.busy_deadline.ns < need) {
            fprintf(stderr, "cg_replay: warning: --busy-deadline-ms %" PRIu64 " is below group timeout + tick (%" PRIu64
                    " ms); BUSY batches may be dropped before the monitor can take them\n",
                    o.busy_deadline.ns / MS, need / MS);
        }
    }

    coid = connect_monitor(cfg.service_name, o.connect_retries, &budget);
    if (coid == -1) goto summary;
    g_cs.connected = 1;

    {
        cg_hello_msg_wire_t hello;
        cg_hello_ack_wire_t ack;
        size_t len = 0;
        char why[96];
        int e;
        memset(&hello, 0, sizeof(hello));
        cg_build_request_header(&hello.header, CG_MSG_HELLO, sizeof(hello), 0, 0);
        hello.hello.min_protocol_version = CG_PROTOCOL_VERSION;
        hello.hello.max_protocol_version = CG_PROTOCOL_VERSION;
        memcpy(hello.hello.config_digest, g_digest, CG_DIGEST_BYTES);
        if (cg_qnx_now(&now) != 0) { g_cs.clock_errors++; goto summary; }
        if (cg_budget_ipc(&budget, now, o.ipc_timeout_ns, &ipc_tmo) != CG_BUDGET_OK) {
            g_cs.deadline_exceeded = 1;
            goto summary;
        }
        e = ipc_call(coid, &hello, sizeof(hello), &ack, sizeof(ack), ipc_tmo, &len);
        if (e != 0) {
            fprintf(stderr, "cg_replay: HELLO: %s\n", strerror(e));
            count_ipc_failure(e);
            goto summary;
        }
        if (cg_check_hello_ack(&ack, len, g_digest, why, sizeof(why)) != CG_ACK_OK) {
            fprintf(stderr, "cg_replay: %s\n", why);
            goto summary;
        }
        g_cs.hello_ok = 1;
        if (o.max_batch > ack.max_batch) o.max_batch = ack.max_batch;
        printf("cg_replay: connected, protocol %u, max_batch %u, %zu frames to send\n",
               ack.negotiated_version, o.max_batch, count);
    }
    if (cg_batcher_init(&batcher, frames, count, o.batch_period_ns, o.max_batch) != 0) {
        fprintf(stderr, "cg_replay: bad batch options\n");
        stop_run = 1;
    }

    while (!stop_run && !g_stop) {
        const cg_scenario_frame_t *picked[CG_MAX_BATCH];
        cg_frame_batch_wire_t msg;
        uint64_t send_offset = 0;
        uint64_t target = 0;
        size_t n = 0;
        size_t bytes;
        const cg_batch_status_t st = cg_batcher_next(&batcher, &send_offset, picked, CG_MAX_BATCH, &n);

        if (st == CG_BATCH_EOF) break;
        if (st != CG_BATCH_READY || cg_scale_offset(send_offset, o.speed, &scaled) != 0 ||
            cg_u64_add(t0, scaled, &target) != 0) {
            fprintf(stderr, "cg_replay: send time not representable\n");
            g_cs.protocol_errors++;
            break;
        }
        if (cg_qnx_now(&now) != 0) { g_cs.clock_errors++; break; }
        /* P0-06 (T24): never start a sleep towards a send time beyond the deadline */
        if (cg_budget_sleep_target(&budget, now, o.speed > 0.0 ? target : now) != CG_BUDGET_OK) {
            g_cs.deadline_exceeded = 1;
            break;
        }
        if (o.speed > 0.0) {
            int e;
            while ((e = cg_qnx_sleep_until(target)) == EINTR && !g_stop) { }
            if (g_stop) break;
            if (e != 0) { fprintf(stderr, "cg_replay: clock_nanosleep: %s\n", strerror(e)); g_cs.clock_errors++; break; }
            if (cg_qnx_now(&now) != 0) { g_cs.clock_errors++; break; }
        }
        for (size_t i = 0; i < n; ++i) {
            uint64_t common = 0;
            if (cg_rebase_signed(t0, picked[i]->capture_offset_ns, o.speed, &common) != 0 ||
                cg_build_wire_frame(&cfg, picked[i], common, &msg.frames[i]) != 0) {
                fprintf(stderr, "cg_replay: cannot build a frame for source %" PRIu32 "\n", picked[i]->source_id);
                stop_run = 1;
            }
        }
        if (stop_run) { g_cs.protocol_errors++; break; }
        bytes = CG_BATCH_PREFIX_BYTES + n * sizeof(cg_frame_wire_t);
        cg_build_request_header(&msg.header, CG_MSG_FRAME_BATCH, (uint32_t)bytes, (uint32_t)n, sizeof(cg_frame_wire_t));
        g_cs.batches++;
        msg.info.request_id = g_cs.batches; /* P1-04: one id per logical batch, kept across BUSY retries */
        msg.info.attempt = 0;
        msg.info.reserved0 = 0;
        cg_budget_clear_phase(&budget); /* the first send is not a BUSY retry */

        for (;;) {
            cg_batch_ack_wire_t ack;
            size_t len = 0;
            uint64_t ts = 0;
            uint64_t te = 0;
            char why[96];
            cg_ack_kind_t kind = CG_ACK_INVALID;
            int e;

            if (g_stop) break; /* never retry after a stop request */
            if (cg_qnx_now(&ts) != 0) { g_cs.clock_errors++; stop_run = 1; break; }
            if (cg_budget_ipc(&budget, ts, o.ipc_timeout_ns, &ipc_tmo) != CG_BUDGET_OK) {
                if (ts >= run_deadline || run_deadline - ts < (o.ipc_timeout_ns < MS ? o.ipc_timeout_ns : MS)) {
                    g_cs.deadline_exceeded = 1;
                    stop_run = 1;
                } else {
                    g_cs.dropped_batches++;      /* this batch's BUSY budget is spent */
                    if (o.abort_on_busy) stop_run = 1;
                }
                break;
            }
            msg.info.attempt++;
            if (msg.info.attempt > 1u) g_cs.retry_attempts++;   /* R32-02: counted when sent */
            e = ipc_call(coid, &msg, bytes, &ack, sizeof(ack), ipc_tmo, &len);
            if (cg_qnx_now(&te) != 0) {
                /* the outcome may be known, the measurement is not: never log a fake 0 */
                g_cs.clock_errors++;
                stop_run = 1;
                te = ts;
            }
            g_cs.batch_attempts++;
            if (e == 0) {
                kind = cg_check_batch_ack(&ack, len, (uint32_t)n, msg.info.request_id, msg.info.attempt, why, sizeof(why));
            }
            if (log != NULL &&
                fprintf(log, "%s,%" PRIu64 ",%zu,%u,%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,%u,%u\n",
                        o.run_id, msg.info.request_id, n, msg.info.attempt,
                        g_cs.clock_errors != 0u ? -2 : (e == 0 ? (int)ack.header.status : -1), send_offset,
                        te >= ts ? te - ts : 0u, e == 0 ? ack.core_processing_ns : 0u,
                        e == 0 ? ack.server_receive_ns : 0u, e == 0 ? ack.accepted_frames : 0u,
                        e == 0 ? ack.rejected_frames : 0u, e == 0 ? ack.queue_depth : 0u) < 0) {
                g_cs.ipc_log_ok = 0;
            }
            uint64_t pause = 0;
            const cg_send_step_t step = cg_after_attempt(&budget, e == 0, kind, !stop_run, te,
                msg.info.attempt, o.retries, o.busy_deadline, o.retry_sleep_ns, &pause);
            if (step == CG_SEND_UNKNOWN_OUTCOME) {
                /* unknown outcome: end the run, do not resend (audit P0-03) */
                fprintf(stderr, "cg_replay: MsgSend(FRAME_BATCH): %s\n", strerror(e));
                count_ipc_failure(e);
                stop_run = 1;
                break;
            }
            if (step == CG_SEND_DONE) {
                g_cs.frames_sent += n;
                g_cs.frames_accepted += ack.accepted_frames;
                g_cs.frames_rejected += ack.rejected_frames;
                break;
            }
            if (stop_run) break;
            if (step != CG_SEND_RETRY && step != CG_SEND_EXHAUSTED) {
                fprintf(stderr, "cg_replay: %s\n", why);
                g_cs.protocol_errors++;
                stop_run = 1;
                break;
            }
            g_cs.busy_replies++;
            {
                if (step == CG_SEND_EXHAUSTED) {
                    if (te >= run_deadline) {
                        g_cs.deadline_exceeded = 1;
                        stop_run = 1;
                    } else {
                        if (o.abort_on_busy) {
                            fprintf(stderr, "cg_replay: monitor stayed BUSY, aborting\n");
                            stop_run = 1;
                        }
                        g_cs.dropped_batches++;
                    }
                    break;
                }
                if (pause != 0u && cg_qnx_sleep_ns(pause) != 0 && !g_stop) {
                    g_cs.clock_errors++; stop_run = 1; break;
                }
            }
        }
        cg_budget_clear_phase(&budget);
    }
    if (g_stop) g_cs.interrupted = 1;

    /* control requests only after a clean data phase; never after a stop request; each one gets
     * only what is left of the control phase and of the run (P0-06) */
    if (!stop_run && !g_stop && !g_cs.deadline_exceeded && g_cs.clock_errors == 0u &&
        cg_qnx_now(&now) != 0) g_cs.clock_errors++;
    if (!stop_run && !g_stop && !g_cs.deadline_exceeded && g_cs.clock_errors == 0u) {
        cg_flush_ack_wire_t fa;
        cg_stats_reply_wire_t st;
        size_t len = 0;
        char why[96];
        cg_budget_set_phase(&budget, now, cg_limit_after(o.ipc_timeout_ns > UINT64_MAX / 3u ? UINT64_MAX : 3u * o.ipc_timeout_ns));
        if (control_bounded(coid, &budget, CG_MSG_FLUSH, &fa, sizeof(fa), o.ipc_timeout_ns, &len) == 0) {
            if (cg_check_flush_ack(&fa, len, why, sizeof(why)) == CG_ACK_OK) {
                g_cs.flush_ok = 1;
                g_cs.flush_logs_drained = (fa.flush_flags & CG_FLUSH_LOGS_DRAINED) != 0u;
                g_cs.flush_windows_closed = fa.windows_closed;
                printf("cg_replay: FLUSH windows_closed=%u windows_timed_out=%u events=%u logs_drained=%d\n",
                       fa.windows_closed, fa.windows_timed_out, fa.events_emitted, g_cs.flush_logs_drained);
            } else {
                fprintf(stderr, "cg_replay: %s\n", why);
                g_cs.protocol_errors++;
            }
        }
        if (!g_stop && control_bounded(coid, &budget, CG_MSG_GET_STATS, &st, sizeof(st), o.ipc_timeout_ns, &len) == 0) {
            if (cg_check_stats_reply(&st, len, why, sizeof(why)) == CG_ACK_OK) {
                g_cs.stats_ok = 1;
                g_cs.stats_frames_received = st.frames_received;
                g_cs.stats_anomalies = st.anomalies_total;
            } else {
                fprintf(stderr, "cg_replay: %s\n", why);
                g_cs.protocol_errors++;
            }
        }
        if (o.send_shutdown && !g_stop) {
            cg_shutdown_ack_wire_t sd;
            if (control_bounded(coid, &budget, CG_MSG_SHUTDOWN, &sd, sizeof(sd), o.ipc_timeout_ns, &len) == 0) {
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
