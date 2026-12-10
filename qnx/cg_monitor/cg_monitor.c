/* cg_monitor - CHRONOGATE server process (QNX SDP 8.0). NOT built or run on a target yet.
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
 * Build flags:
 *   -DCG_ENABLE_DEMO_SHUTDOWN=1  accept SHUTDOWN from the session owner (isolated tests only)
 *   -DCG_ACCEPT_IO_CONNECT=1     reply EOK to _IO_CONNECT - only if the day-1 probe shows that
 *                                name_open() on your target needs it (default off)
 */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "../common/cg_qnx_util.h"
#include "cg_config.h"
#include "cg_core.h"
#include "cg_dispatch.h"
#include "cg_log.h"
#include "cg_protocol.h"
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
static cg_log_t g_log;
static cg_server_t g_server;
static cg_receive_buffer_t g_rx;
static cg_reply_buffer_t g_reply;
static cg_server_summary_t g_ss;
static cg_tick_stats_t g_ticks;
static uint64_t g_tick_ns;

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
    fprintf(stderr, "usage: cg_monitor -c CONFIG -o RUN_DIR -r RUN_ID [--overwrite] [--fsync]\n");
}

static uint64_t client_id_from_scoid(int scoid)
{
    return (uint64_t)(uint32_t)scoid;
}

/* drain (or barrier) with its cost measured: it delays the next MsgReceive */
static int drain_measured(int barrier)
{
    uint64_t t0 = 0;
    uint64_t t1 = 0;
    int rc;
    const int c0 = cg_qnx_now(&t0);
    rc = barrier ? cg_log_barrier(&g_log) : cg_log_drain(&g_log);
    if (c0 != 0 || cg_qnx_now(&t1) != 0 || t1 < t0) {
        g_ss.clock_errors++;           /* a missing measurement is reported, never recorded as 0 */
    } else {
        cg_drain_stats_update(&g_ss, t1 - t0); /* P0-08: count, max, histogram, over-budget */
    }
    return rc;
}

static void handle_pulse(const struct _pulse *p, uint64_t now)
{
    switch (p->code) {
    case _PULSE_CODE_DISCONNECT:
        /* all connections of a client are gone (name_close or a crash): close its windows,
         * confirm gaps, push the log to the OS, then release the server connection */
        cg_server_client_disconnected(&g_server, client_id_from_scoid(p->scoid), now);
        (void)drain_measured(1);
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
        (void)drain_measured(0);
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
    const char *stop_reason = "startup_error";
    unsigned probes = 0;
    uint64_t now = 0;
    struct sigaction sa;
    cg_reasons_t reasons;
    const char *status;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--overwrite") == 0) { overwrite = 1; continue; }
        if (strcmp(argv[i], "--fsync") == 0) { do_fsync = 1; continue; }
        if (i + 1 >= argc) { usage(); return 2; }
        if (strcmp(argv[i], "-c") == 0) config_path = argv[++i];
        else if (strcmp(argv[i], "-o") == 0) run_dir = argv[++i];
        else if (strcmp(argv[i], "-r") == 0) run_id = argv[++i];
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
    for (uint32_t i = 0; i < cfg.source_count; ++i) {
        if (!cfg.sources[i].rate_declared) fprintf(stderr, "CHRONOGATE: source %u rate_hz not declared; capacity envelope is unverified\n", cfg.sources[i].id);
    }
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
            if (cg_log_failed(&g_log)) { stop_reason = "io_error"; break; }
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

        memset(&g_reply, 0, sizeof(g_reply));
        cg_server_dispatch(&g_server, g_rx.raw, (size_t)msglen, client_id_from_scoid(info.scoid), now, &g_reply, &res);
        if (res.flush_barrier) {
            /* FLUSH: logs reach the OS before the ACK claims LOGS_DRAINED */
            cg_server_finish_flush(&g_reply, drain_measured(1) == 0);
        }
        if (cg_qnx_now(&before_reply) != 0) { g_ss.clock_errors++; before_reply = now; }
        if (res.kind == CG_DISPATCH_ERROR) {
            (void)MsgError(rcvid, res.error);
        } else if (MsgReply(rcvid, (long)res.reply_len, &g_reply, res.reply_len) == -1) {
            fprintf(stderr, "cg_monitor: MsgReply: %s\n", strerror(errno));
            g_ss.reply_errors++;
        }

        /* everything below runs after the client was unblocked */
        if (res.is_batch) {
            cg_batch_record_t rec;
            memset(&rec, 0, sizeof(rec));
            rec.batch_id = res.batch_id;
            rec.request_id = res.request_id;
            rec.attempt = res.attempt;
            rec.session_id = g_server.session_id;
            rec.arrival_ns = now;
            rec.core_ns = res.core_ns;
            rec.handler_ns = before_reply >= now ? before_reply - now : 0u;
            rec.frames = res.frames;
            rec.accepted = res.accepted;
            rec.rejected = res.rejected;
            rec.status = res.status;
            rec.queue_depth = res.queue_depth;
            rec.queue_capacity = res.queue_capacity;
            rec.pending_windows = res.pending_windows;
            rec.pending_capacity = res.pending_capacity;
            if (res.pending_windows > g_ss.pending_windows_max) g_ss.pending_windows_max = res.pending_windows;
            cg_log_batch(&g_log, &rec);
        }
        if (res.request_type == CG_MSG_HELLO && g_server.session_active) g_ss.sessions = g_server.next_session_id;
        (void)drain_measured(0);
        if (cg_log_failed(&g_log)) { stop_reason = "io_error"; break; }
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
    if (timer_created && timer_delete(timer_id) != 0) fprintf(stderr, "cg_monitor: timer_delete: %s\n", strerror(errno));
    if (self_coid != -1) (void)ConnectDetach(self_coid);
    if (attach != NULL && name_detach(attach, 0) != 0) fprintf(stderr, "cg_monitor: name_detach: %s\n", strerror(errno));

    g_ss.stop_reason = stop_reason;
    g_ss.ticks = g_ticks.ticks;
    g_ss.late_ticks = g_ticks.late;
    g_ss.tick_interval_max_ns = g_ticks.interval_max_ns;
    if (log_open) g_ss.log_close_ok = cg_log_close(&g_log, do_fsync) == 0;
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
    for (size_t i = 0; i < reasons.n; ++i) fprintf(stderr, "cg_monitor: %s\n", reasons.items[i]);
    return strcmp(status, "COMPLETE") == 0 ? 0 : 1;
}
