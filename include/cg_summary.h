/* Run summaries (server_summary.json, client_summary.json): flat JSON objects written atomically
 * (<path>.tmp, optional fsync, rename). The status is derived here from the counters, in one place,
 * so cg_monitor, cg_replay and cg_host_sim cannot disagree on what COMPLETE means.
 * Schema: docs/run_artifacts.md. */
#ifndef CG_SUMMARY_H
#define CG_SUMMARY_H

#include <stddef.h>
#include <stdint.h>

#include "cg_sha256.h"
#include "cg_types.h"

#define CG_JSON_MAX 8192u
#define CG_DRAIN_BUCKETS 6u     /* <=10us, <=100us, <=1ms, <=10ms, <=100ms, >100ms */
#define CG_REASONS_MAX 16u

typedef struct {
    char   buf[CG_JSON_MAX];
    size_t len;
    int    overflow;
    int    first;
} cg_json_t;

void cg_json_begin(cg_json_t *j);
void cg_json_str(cg_json_t *j, const char *key, const char *value);
void cg_json_u64(cg_json_t *j, const char *key, uint64_t value);
void cg_json_bool(cg_json_t *j, const char *key, int value);
void cg_json_str_array(cg_json_t *j, const char *key, const char *const *items, size_t n);
void cg_json_end(cg_json_t *j);
/* Atomic write; returns 0 on success. */
int  cg_json_write_file(const cg_json_t *j, const char *path, int do_fsync);

typedef struct {
    const char *items[CG_REASONS_MAX];
    size_t n;
} cg_reasons_t;

void cg_reasons_add(cg_reasons_t *r, const char *reason);

/* ---------------- server ---------------- */

typedef struct {
    const char *run_id;
    const char *mode;           /* "qnx" or "host" */
    const char *stop_reason;    /* shutdown | signal | end_of_run | io_error | receive_error | ... */
    const char *capacity_envelope; /* VERIFIED | UNDECLARED | EXCEEDED (cg_config_envelope, S32-01) */
    char config_sha256[CG_SHA256_HEX];   /* bytes of the file given with -c */
    char config_digest[CG_SHA256_HEX];   /* canonical digest of the effective config (P0-10) */
    uint64_t config_mismatches;          /* HELLOs refused for a different config digest */
    uint64_t duplicate_requests;         /* batches refused as already committed */
    uint64_t sessions;
    uint64_t batches, busy_batches;
    uint64_t frames_received, frames_accepted, frames_rejected;
    uint64_t events_total, anomalies_total;
    uint64_t log_events_written, log_batches_written, log_events_dropped, log_batches_dropped;
    uint64_t log_windows_written, log_windows_dropped;
    /* windows (Swiss-clock P0-04): by_status and by_reason each sum to windows_closed */
    uint64_t windows_closed;
    uint64_t windows_by_status[CG_WSTATUS_COUNT];
    uint64_t windows_by_reason[CG_CLOSE_COUNT];
    uint64_t samples_evicted;
    /* V3.3 (schema /3): window evidence and verdict, exact losses per ledger reason */
    uint64_t windows_by_evidence[CG_EVIDENCE_COUNT];
    uint64_t windows_by_verdict[CG_VERDICT_COUNT];
    uint64_t samples_lost[CG_LOSS_REASONS];
    uint64_t ledger_merges;
    uint64_t ref_contract_violations;
    int      io_errno;
    int      log_close_ok;
    uint64_t reply_errors;
    uint64_t system_messages;
    int      timer_ok;
    uint64_t ticks, late_ticks, tick_interval_max_ns, ticks_compressed;
    uint64_t drain_count, drain_ns_total, drain_ns_max;
    /* P0-08: the log drain runs on the server thread after MsgReply and delays the next MsgReceive
     * and tick by its duration; measured against a budget, with a coarse histogram */
    uint64_t drain_budget_ns, drain_over_budget;
    uint64_t drain_hist[CG_DRAIN_BUCKETS];
    uint64_t clock_errors;      /* a failed clock read: a measurement is missing */
    uint64_t pending_windows_max;
    int      fsync_enabled;
    uint64_t core_static_bytes, log_static_bytes;
} cg_server_summary_t;

/* Fills reasons; returns "COMPLETE" or "INCOMPLETE". */
const char *cg_server_status(const cg_server_summary_t *s, cg_reasons_t *reasons);
/* Copy the core and log counters (one place for cg_monitor and cg_host_sim). */
struct cg_core_stats_s;
struct cg_log_s;
void cg_server_summary_from_counters(cg_server_summary_t *s, const struct cg_core_stats_s *core,
                                     const struct cg_log_s *log);
int cg_server_summary_write(const cg_server_summary_t *s, const char *path, int do_fsync);

/* ---------------- client ---------------- */

typedef struct {
    const char *run_id;
    const char *mode;           /* "qnx" or "host" */
    char config_sha256[CG_SHA256_HEX];
    char config_digest[CG_SHA256_HEX];
    char scenario_sha256[CG_SHA256_HEX];
    uint64_t frames_planned, frames_sent, frames_accepted, frames_rejected;
    uint64_t batches, batch_attempts, dropped_batches;
    uint64_t busy_replies;     /* BUSY replies received (R32-02) */
    uint64_t retry_attempts;   /* attempts after the first of a batch, actually sent */
    uint64_t skipped_operations; /* FLUSH / STATS not started (data phase not clean, or no budget) */
    uint64_t failed_operations;  /* FLUSH / STATS started without success */
    const char *outcome;       /* cg_client_outcome_name() of the client automaton */
    uint64_t ipc_timeouts, ipc_errors, protocol_errors;
    uint64_t clock_errors;      /* a failed clock read or sleep: the run's measurements are void (P0-06) */
    int connected, hello_ok;
    int interrupted, deadline_exceeded, startup_error;
    int flush_ok, flush_logs_drained, stats_ok, ipc_log_ok;
    uint64_t flush_windows_closed, stats_frames_received, stats_anomalies;
} cg_client_summary_t;

/* Returns COMPLETE, INCOMPLETE, INTERRUPTED, TIMEOUT or ERROR and fills reasons. */
const char *cg_client_status(const cg_client_summary_t *c, cg_reasons_t *reasons);
int cg_client_summary_write(const cg_client_summary_t *c, const char *path, int do_fsync);

static inline void cg_drain_stats_update(cg_server_summary_t *s, uint64_t dt_ns)
{
    uint64_t limit = UINT64_C(10000);
    uint32_t b = 0;
    s->drain_count++;
    s->drain_ns_total += dt_ns;
    if (dt_ns > s->drain_ns_max) s->drain_ns_max = dt_ns;
    if (s->drain_budget_ns > 0u && dt_ns > s->drain_budget_ns) s->drain_over_budget++;
    while (b + 1u < CG_DRAIN_BUCKETS && dt_ns > limit) { ++b; limit *= 10u; }
    s->drain_hist[b]++;
}

/* Timer-pulse bookkeeping (audit P0-04): ticks are not trusted as a time scale; each tick reads the
 * monotonic clock, and the observed interval between ticks is recorded as scheduling lag. */
typedef struct {
    uint64_t ticks;
    uint64_t last_ns;
    uint64_t interval_max_ns;
    uint64_t late;            /* interval > 2 periods */
} cg_tick_stats_t;

static inline void cg_tick_stats_update(cg_tick_stats_t *t, uint64_t now_ns, uint64_t period_ns)
{
    if (t->ticks > 0u && now_ns >= t->last_ns) {
        const uint64_t iv = now_ns - t->last_ns;
        if (iv > t->interval_max_ns) t->interval_max_ns = iv;
        if (period_ns > 0u && period_ns <= UINT64_MAX / 2u && iv > 2u * period_ns) t->late++;
    }
    t->ticks++;
    t->last_ns = now_ns;
}

#endif /* CG_SUMMARY_H */
