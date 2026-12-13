/* Host-only simulation: runs a scenario through the SAME validation, dispatch, core, log and
 * reply-check code as the QNX processes, in-process and in VIRTUAL time (arrival = t0 + send offset).
 * Events are deterministic; core_ns is measured on the host and says nothing about QNX.
 * There is no transport here: handler_ns is not measured (0) and there is no ipc.csv.
 *
 * Exit code: 0 only if both summaries are COMPLETE; 1 run failed / INCOMPLETE; 2 usage. */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cg_client.h"
#include "cg_client_fsm.h"
#include "cg_budget.h"
#include "cg_config.h"
#include "cg_core.h"
#include "cg_dispatch.h"
#include "cg_log.h"
#include "cg_runio.h"
#include "cg_scenario.h"
#include "cg_sha256.h"
#include "cg_summary.h"
#include "cg_time.h"

#define VIRTUAL_EPOCH_NS     UINT64_C(10000000000) /* 10 s */
#define HOST_CLIENT_ID       1u
#define BUSY_RETRY_NS        UINT64_C(10000000)    /* 10 ms of virtual time per retry */
#define BUSY_DEADLINE_NS     UINT64_C(2000000000)  /* give up a batch after 2 s of BUSY (> group timeout) */
#define MAX_CATCHUP_TICKS    UINT64_C(100000)      /* longer gaps are compressed (counted in summary) */

static cg_core_t g_core;
static uint8_t g_digest[CG_DIGEST_BYTES];
static cg_log_t g_log;
static cg_server_t g_server;
static cg_tick_stats_t g_ticks;
static uint64_t g_next_tick;
static uint64_t g_ticks_compressed;
static cg_server_summary_t g_ss;
static cg_client_summary_t g_cs;

static uint64_t host_clock_ns(void *ctx)
{
    struct timespec ts;
    (void)ctx;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: cg_host_sim -c CONFIG [-s SCENARIO.csv] [-o OUTDIR] [-r RUN_ID]\n"
            "                   [-p BATCH_PERIOD_MS] [-b MAX_BATCH] [--overwrite] [--fsync]\n");
}

static void drain_measured(void)
{
    const uint64_t t0 = host_clock_ns(NULL);
    uint64_t t1;
    (void)cg_log_drain(&g_log);
    t1 = host_clock_ns(NULL);
    cg_drain_stats_update(&g_ss, t1 >= t0 ? t1 - t0 : 0u); /* host wall clock: indicative only */
}

/* Runs every virtual tick up to `now`. A gap of more than MAX_CATCHUP_TICKS is compressed: the
 * intermediate ticks are skipped (counted), timeouts then fire at the first tick after the gap. */
static int run_ticks_until(uint64_t now, uint64_t tick_ns)
{
    if (g_next_tick > now) return 0;
    if ((now - g_next_tick) / tick_ns > MAX_CATCHUP_TICKS) {
        const uint64_t skip = (now - g_next_tick) / tick_ns;
        g_ticks_compressed += skip;
        g_next_tick += skip * tick_ns; /* <= now, cannot overflow */
    }
    while (g_next_tick <= now) {
        cg_server_tick(&g_server, g_next_tick);
        cg_tick_stats_update(&g_ticks, g_next_tick, tick_ns);
        if (cg_u64_add(g_next_tick, tick_ns, &g_next_tick) != 0) return -1;
    }
    return 0;
}

static void log_batch(const cg_dispatch_result_t *res, uint64_t now)
{
    cg_batch_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.request_id = res->request_id;
    rec.attempt = res->attempt;
    rec.batch_id = res->batch_id;
    rec.session_id = g_server.session_id;
    rec.arrival_ns = now;
    rec.core_ns = res->core_ns;
    rec.handler_ns = 0; /* no transport on the host */
    rec.frames = res->frames;
    rec.accepted = res->accepted;
    rec.rejected = res->rejected;
    rec.status = res->status;
    rec.queue_depth = res->queue_depth;
    rec.queue_capacity = res->queue_capacity;
    rec.pending_windows = res->pending_windows;
    rec.pending_capacity = res->pending_capacity;
    if (res->pending_windows > g_ss.pending_windows_max) g_ss.pending_windows_max = res->pending_windows;
    cg_log_batch(&g_log, &rec);
}

/* ---- host adapters of the client automaton: virtual clock, direct server calls ---- */
typedef struct {
    const cg_config_t *cfg;
    cg_batcher_t *batcher;
    uint64_t t0;
    uint64_t vnow;          /* virtual time; never goes backwards */
    int scenario_error;
} host_client_t;

static int host_now(void *ctx, uint64_t *t)
{
    *t = ((const host_client_t *)ctx)->vnow;
    return 0;
}

/* Virtual sleep: every timer tick up to target runs first, as on the target. */
static int host_sleep_until(void *ctx, uint64_t target)
{
    host_client_t *h = (host_client_t *)ctx;
    if (target <= h->vnow) return 0;
    if (run_ticks_until(target, h->cfg->tick_ns) != 0) { h->scenario_error = 1; return -1; }
    h->vnow = target;
    return 0;
}

static cg_io_result_t host_connect(void *ctx, uint64_t timeout_ns)
{
    (void)ctx; (void)timeout_ns;
    g_cs.connected = 1;
    return CG_IO_OK;
}

static cg_io_result_t host_call(void *ctx, const void *req, size_t req_len, void *rep, size_t rep_cap,
                                uint64_t timeout_ns, size_t *rep_len)
{
    host_client_t *h = (host_client_t *)ctx;
    cg_message_header_wire_t hd;
    cg_reply_buffer_t reply;
    cg_dispatch_result_t res;
    (void)timeout_ns;
    memcpy(&hd, req, sizeof(hd));
    if (hd.message_type != CG_MSG_HELLO && run_ticks_until(h->vnow, h->cfg->tick_ns) != 0) {
        h->scenario_error = 1;
        return CG_IO_TRANSPORT;
    }
    memset(&reply, 0, sizeof(reply));
    cg_server_dispatch(&g_server, req, req_len, HOST_CLIENT_ID, h->vnow, &reply, &res);
    if (res.kind != CG_DISPATCH_REPLY) {
        fprintf(stderr, "request rejected by validation: errno %d\n", res.error);
        return CG_IO_TRANSPORT;
    }
    if (hd.message_type == CG_MSG_FRAME_BATCH) log_batch(&res, h->vnow);
    if (res.flush_barrier) cg_server_finish_flush(&reply, cg_log_barrier(&g_log) == 0);
    if (hd.message_type != CG_MSG_HELLO) drain_measured();
    if (res.reply_len > rep_cap) return CG_IO_TRANSPORT;
    memcpy(rep, &reply, res.reply_len);
    *rep_len = res.reply_len;
    return CG_IO_OK;
}

static int host_next_batch(void *ctx, cg_frame_batch_wire_t *msg, uint32_t *n, uint64_t *send_offset)
{
    host_client_t *h = (host_client_t *)ctx;
    const cg_scenario_frame_t *picked[CG_MAX_BATCH];
    size_t k = 0;
    uint64_t at;
    const cg_batch_status_t st = cg_batcher_next(h->batcher, send_offset, picked, CG_MAX_BATCH, &k);
    if (st == CG_BATCH_EOF) return 0;
    if (st != CG_BATCH_READY || cg_u64_add(h->t0, *send_offset, &at) != 0) {
        fprintf(stderr, "batcher: send time not representable\n");
        h->scenario_error = 1;
        return -1;
    }
    for (size_t i = 0; i < k; ++i) {
        uint64_t common;
        if (cg_rebase_signed(h->t0, picked[i]->capture_offset_ns, 1.0, &common) != 0 ||
            cg_build_wire_frame(h->cfg, picked[i], common, &msg->frames[i]) != 0) {
            fprintf(stderr, "cannot build a frame for source %" PRIu32 "\n", picked[i]->source_id);
            h->scenario_error = 1;
            return -1;
        }
    }
    *n = (uint32_t)k;
    return 1;
}

int main(int argc, char **argv)
{
    const char *config_path = NULL;
    const char *scenario_path = NULL;
    const char *out_dir = "logs/host_run";
    const char *run_id = "host_run";
    uint64_t batch_period_ns = 0;
    uint32_t max_batch = CG_MAX_BATCH;
    int overwrite = 0;
    int do_fsync = 0;
    int rc = 1;
    int log_open = 0;
    cg_config_t cfg;
    char err[512];
    char path[600];
    cg_scenario_frame_t *frames = NULL;
    size_t cap;
    size_t count = 0;
    cg_scenario_bounds_t bounds;
    cg_batcher_t batcher;
    uint64_t t0 = VIRTUAL_EPOCH_NS;
    uint64_t last_now = 0;
    const char *stop_reason = "end_of_run";
    cg_reasons_t rs;
    cg_reasons_t rc_reasons;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "--overwrite") == 0) { overwrite = 1; continue; }
        if (strcmp(a, "--fsync") == 0) { do_fsync = 1; continue; }
        if (i + 1 >= argc) { usage(); return 2; }
        if (strcmp(a, "-c") == 0) config_path = argv[++i];
        else if (strcmp(a, "-s") == 0) scenario_path = argv[++i];
        else if (strcmp(a, "-o") == 0) out_dir = argv[++i];
        else if (strcmp(a, "-r") == 0) run_id = argv[++i];
        else if (strcmp(a, "-p") == 0) {
            uint64_t ms = strtoull(argv[++i], NULL, 10);
            if (cg_u64_mul(ms, UINT64_C(1000000), &batch_period_ns) != 0) { usage(); return 2; }
        } else if (strcmp(a, "-b") == 0) max_batch = (uint32_t)strtoul(argv[++i], NULL, 10);
        else { usage(); return 2; }
    }
    if (config_path == NULL) { usage(); return 2; }
    if (!cg_run_id_valid(run_id)) {
        fprintf(stderr, "run id must be 1..63 characters of [A-Za-z0-9._-]\n");
        return 2;
    }

    memset(&g_ss, 0, sizeof(g_ss));
    memset(&g_cs, 0, sizeof(g_cs));
    g_ss.run_id = run_id;
    g_ss.mode = "host";
    g_ss.timer_ok = 1; /* virtual ticks */
    g_ss.fsync_enabled = do_fsync;
    g_ss.core_static_bytes = sizeof(g_core);
    g_ss.log_static_bytes = sizeof(g_log);
    g_cs.run_id = run_id;
    g_cs.mode = "host";
    g_cs.ipc_log_ok = 1; /* no ipc.csv on the host */

    if (cg_config_load(config_path, &cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "config: %s\n", err);
        return 1;
    }
    g_ss.capacity_envelope = cg_envelope_status_name(cg_config_report_envelope(&cfg, "CHRONOGATE", stderr));
    if (cg_sha256_file(config_path, g_ss.config_sha256, NULL) != 0) {
        fprintf(stderr, "cannot hash %s\n", config_path);
        return 1;
    }
    memcpy(g_cs.config_sha256, g_ss.config_sha256, sizeof(g_cs.config_sha256));
    cg_config_digest(&cfg, g_digest);
    cg_sha256_hex(g_digest, g_cs.config_digest);   /* the server side records its own after init */

    cap = cg_scenario_capacity_needed(&cfg);
    if (cap < 200000u) cap = 200000u;
    frames = (cg_scenario_frame_t *)calloc(cap, sizeof(*frames));
    if (frames == NULL) { fprintf(stderr, "out of memory\n"); return 1; }

    if (scenario_path != NULL) {
        FILE *fp = fopen(scenario_path, "r");
        int bad;
        if (fp == NULL) { fprintf(stderr, "cannot open %s: %s\n", scenario_path, strerror(errno)); goto done; }
        bad = cg_scenario_read_csv(fp, frames, cap, &count, err, sizeof(err));
        (void)fclose(fp);
        if (bad != 0) { fprintf(stderr, "%s: %s\n", scenario_path, err); goto done; }
    } else if (cg_scenario_generate(&cfg, frames, cap, &count) != 0) {
        fprintf(stderr, "scenario generation failed\n");
        goto done;
    }
    /* P0-01: every offset is checked before anything runs */
    if (cg_scenario_validate(&cfg, frames, count, &bounds, err, sizeof(err)) != 0) {
        fprintf(stderr, "scenario: %s\n", err);
        goto done;
    }
    /* a capture before the run start is legal (and anomalous); keep it representable */
    if (bounds.min_capture_offset_ns < 0 &&
        cg_u64_add(t0, (uint64_t)(-(bounds.min_capture_offset_ns + 1)) + 1u, &t0) != 0) {
        fprintf(stderr, "scenario: capture_offset range not representable\n");
        goto done;
    }
    if (cg_batcher_init(&batcher, frames, count, batch_period_ns, max_batch) != 0) {
        fprintf(stderr, "bad batch options (max batch 1..%u, period <= 30 days)\n", CG_MAX_BATCH);
        goto done;
    }

    if (cg_prepare_run_dir(out_dir, overwrite, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        goto done;
    }
    if (cg_log_open(&g_log, out_dir, run_id) != 0) {
        fprintf(stderr, "cannot open logs in %s: %s\n", out_dir, strerror(g_log.io_errno));
        goto done;
    }
    log_open = 1;
    if (cg_path_join(path, sizeof(path), out_dir, "config.conf") != 0 || cg_copy_file(config_path, path) != 0) {
        fprintf(stderr, "cannot copy the config into %s\n", out_dir);
        stop_reason = "io_error";
        goto finish;
    }
    if (cg_path_join(path, sizeof(path), out_dir, "scenario.csv") == 0) {
        FILE *fp = fopen(path, "w");
        int bad = (fp == NULL) || cg_scenario_write_csv(fp, frames, count) != 0;
        if (fp != NULL && fclose(fp) != 0) bad = 1;
        if (bad || cg_sha256_file(path, g_cs.scenario_sha256, NULL) != 0) {
            fprintf(stderr, "cannot write %s\n", path);
            stop_reason = "io_error";
            goto finish;
        }
    }

    if (cg_core_init(&g_core, &cfg, cg_log_event_sink, &g_log) != 0) {
        fprintf(stderr, "core init failed\n");
        stop_reason = "startup_error";
        goto finish;
    }
    cg_core_set_window_sink(&g_core, cg_log_window_sink, &g_log);
    cg_server_init(&g_server, &g_core, host_clock_ns, NULL, 0);
    cg_sha256_hex(g_server.config_digest, g_ss.config_digest);
    g_ss.drain_budget_ns = cfg.drain_budget_ns;
    g_cs.frames_planned = count;
    {
        /* V3.3 stage C: the portable client automaton (cg_client_fsm) on a virtual clock; the
         * transport is a direct call into the server. cg_replay shares the automaton's decisions. */
        host_client_t hc;
        cg_client_t client;
        cg_client_params_t p;
        cg_client_io_t io;
        cg_client_outcome_t out;
        memset(&hc, 0, sizeof(hc));
        hc.cfg = &cfg;
        hc.batcher = &batcher;
        hc.t0 = t0;
        hc.vnow = t0;
        memset(&p, 0, sizeof(p));
        p.run_deadline_ns = UINT64_MAX;          /* virtual time: no wall-clock run deadline */
        p.schedule_origin_ns = t0;
        p.paced = 1;
        p.connect_attempts = 1;
        p.ipc_timeout_ns = UINT64_MAX / 4u;      /* a direct call cannot time out */
        p.busy_limit = cg_limit_after(BUSY_DEADLINE_NS);
        p.retries = UINT32_MAX;
        p.retry_pause_ns = BUSY_RETRY_NS;
        p.stop_on_busy = cfg.overflow_policy == CG_OVERFLOW_STRICT_BACKPRESSURE;
        p.control_limit_ns = UINT64_MAX / 4u;
        p.config_digest = g_digest;
        io.ctx = &hc;
        io.now = host_now;
        io.sleep_until = host_sleep_until;
        io.connect = host_connect;
        io.call = host_call;
        io.next_batch = host_next_batch;
        io.on_attempt = NULL;                    /* no ipc.csv on the host */
        io.stop_requested = NULL;
        g_next_tick = t0 + cfg.tick_ns;          /* t0 <= 10 s + 30 days: cannot overflow */
        out = cg_client_run(&client, &g_cs, &p, &io);
        last_now = hc.vnow;
        if (client.why[0] != '\0' && (out == CG_OUT_PROTOCOL_ERROR || out == CG_OUT_HELLO_FAILED))
            fprintf(stderr, "client: %s\n", client.why);
        if (g_cs.hello_ok) g_ss.sessions = 1;
        if (out == CG_OUT_HELLO_FAILED) stop_reason = "startup_error";
        else if (out == CG_OUT_STRICT_STOP) stop_reason = "strict_backpressure_budget_exhausted";
        else if (out == CG_OUT_SOURCE_ERROR || hc.scenario_error) stop_reason = "scenario_error";
        if (g_cs.stats_ok)
            printf("STATS: frames=%" PRIu64 " anomalies=%" PRIu64 "\n", g_cs.stats_frames_received, g_cs.stats_anomalies);
        if (out == CG_OUT_HELLO_FAILED) goto finish;
    }
    cg_server_client_disconnected(&g_server, HOST_CLIENT_ID, last_now);
    if (cg_log_failed(&g_log) && strcmp(stop_reason, "end_of_run") == 0) stop_reason = "io_error";

finish:
    g_ss.stop_reason = stop_reason;
    g_ss.ticks = g_ticks.ticks;
    g_ss.late_ticks = g_ticks.late;
    g_ss.tick_interval_max_ns = g_ticks.interval_max_ns;
    g_ss.ticks_compressed = g_ticks_compressed;
    if (log_open) g_ss.log_close_ok = cg_log_close(&g_log, do_fsync) == 0;
    cg_server_summary_from_counters(&g_ss, &g_core.stats, &g_log);
    g_ss.config_mismatches = g_server.config_mismatches;
    g_ss.duplicate_requests = g_server.duplicate_requests;
    if (cg_path_join(path, sizeof(path), out_dir, "server_summary.json") != 0 ||
        cg_server_summary_write(&g_ss, path, do_fsync) != 0) {
        fprintf(stderr, "cannot write server_summary.json\n");
        goto done;
    }
    if (cg_path_join(path, sizeof(path), out_dir, "client_summary.json") != 0 ||
        cg_client_summary_write(&g_cs, path, do_fsync) != 0) {
        fprintf(stderr, "cannot write client_summary.json\n");
        goto done;
    }
    {
        const char *ss = cg_server_status(&g_ss, &rs);
        const char *cs = cg_client_status(&g_cs, &rc_reasons);
        printf("server=%s client=%s frames=%zu output=%s\n", ss, cs, count, out_dir);
        for (size_t i = 0; i < rs.n; ++i) fprintf(stderr, "server: %s\n", rs.items[i]);
        for (size_t i = 0; i < rc_reasons.n; ++i) fprintf(stderr, "client: %s\n", rc_reasons.items[i]);
        rc = (strcmp(ss, "COMPLETE") == 0 && strcmp(cs, "COMPLETE") == 0) ? 0 : 1;
    }

done:
    free(frames);
    return rc;
}
