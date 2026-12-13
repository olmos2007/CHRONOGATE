#include "cg_summary.h"

#include "cg_core.h"
#include "cg_log.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#if defined(__unix__) || defined(__QNX__) || defined(__APPLE__)
#include <unistd.h>
#define CG_HAVE_FSYNC 1
#endif

static void put(cg_json_t *j, const char *s, size_t n)
{
    if (j->overflow || j->len + n >= sizeof(j->buf)) {
        j->overflow = 1;
        return;
    }
    memcpy(j->buf + j->len, s, n);
    j->len += n;
    j->buf[j->len] = '\0';
}

static void puts_raw(cg_json_t *j, const char *s) { put(j, s, strlen(s)); }

static void put_string(cg_json_t *j, const char *s)
{
    put(j, "\"", 1u);
    for (const unsigned char *p = (const unsigned char *)(s != NULL ? s : ""); *p != '\0'; ++p) {
        char esc[8];
        if (*p == '"' || *p == '\\') {
            esc[0] = '\\';
            esc[1] = (char)*p;
            put(j, esc, 2u);
        } else if (*p < 0x20u) {
            (void)snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)*p);
            puts_raw(j, esc);
        } else {
            put(j, (const char *)p, 1u);
        }
    }
    put(j, "\"", 1u);
}

static void key(cg_json_t *j, const char *k)
{
    puts_raw(j, j->first ? "\n  " : ",\n  ");
    j->first = 0;
    put_string(j, k);
    puts_raw(j, ": ");
}

void cg_json_begin(cg_json_t *j)
{
    j->len = 0;
    j->overflow = 0;
    j->first = 1;
    j->buf[0] = '\0';
    puts_raw(j, "{");
}

void cg_json_str(cg_json_t *j, const char *k, const char *value) { key(j, k); put_string(j, value); }

void cg_json_u64(cg_json_t *j, const char *k, uint64_t value)
{
    char num[32];
    (void)snprintf(num, sizeof(num), "%" PRIu64, value);
    key(j, k);
    puts_raw(j, num);
}

void cg_json_bool(cg_json_t *j, const char *k, int value) { key(j, k); puts_raw(j, value ? "true" : "false"); }

void cg_json_str_array(cg_json_t *j, const char *k, const char *const *items, size_t n)
{
    key(j, k);
    puts_raw(j, "[");
    for (size_t i = 0; i < n; ++i) {
        if (i > 0u) puts_raw(j, ", ");
        put_string(j, items[i]);
    }
    puts_raw(j, "]");
}

void cg_json_end(cg_json_t *j) { puts_raw(j, "\n}\n"); }

int cg_json_write_file(const cg_json_t *j, const char *path, int do_fsync)
{
    char tmp[600];
    FILE *fp;
    int bad = 0;
    if (j->overflow) return -1;
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= sizeof(tmp)) return -1;
    fp = fopen(tmp, "w");
    if (fp == NULL) return -1;
    if (fwrite(j->buf, 1u, j->len, fp) != j->len) bad = 1;
    if (fflush(fp) != 0) bad = 1;
#ifdef CG_HAVE_FSYNC
    if (do_fsync && fsync(fileno(fp)) != 0) bad = 1;
#else
    (void)do_fsync;
#endif
    if (fclose(fp) != 0) bad = 1;
    if (bad || rename(tmp, path) != 0) {
        (void)remove(tmp);
        return -1;
    }
    return 0;
}

void cg_reasons_add(cg_reasons_t *r, const char *reason)
{
    if (r->n < CG_REASONS_MAX) r->items[r->n++] = reason;
}

/* ---------------- server ---------------- */

const char *cg_server_status(const cg_server_summary_t *s, cg_reasons_t *r)
{
    const char *stop = s->stop_reason != NULL ? s->stop_reason : "unknown";
    r->n = 0;
    if (strcmp(stop, "shutdown") != 0 && strcmp(stop, "signal") != 0 && strcmp(stop, "end_of_run") != 0) {
        cg_reasons_add(r, "abnormal_stop");
    }
    if (s->io_errno != 0) cg_reasons_add(r, "log_io_error");
    if (!s->log_close_ok) cg_reasons_add(r, "log_close_failed");
    if (s->log_events_dropped != 0u || s->log_batches_dropped != 0u || s->log_windows_dropped != 0u) {
        cg_reasons_add(r, "log_records_dropped");
    }
    {
        uint64_t st = 0, re = 0;
        for (uint32_t k = 0; k < (uint32_t)CG_WSTATUS_COUNT; ++k) st += s->windows_by_status[k];
        for (uint32_t k = 0; k < (uint32_t)CG_CLOSE_COUNT; ++k) re += s->windows_by_reason[k];
        if (st != s->windows_closed || re != s->windows_closed ||
            s->log_windows_written + s->log_windows_dropped != s->windows_closed) {
            cg_reasons_add(r, "window_ledger_mismatch");
        }
    }
    if (s->reply_errors != 0u) cg_reasons_add(r, "reply_errors");
    if (s->duplicate_requests != 0u) cg_reasons_add(r, "duplicate_requests");
    if (s->clock_errors != 0u) cg_reasons_add(r, "clock_error");
    if (!s->timer_ok) cg_reasons_add(r, "timer_unavailable");
    if (s->sessions == 0u) cg_reasons_add(r, "no_session");
    return r->n == 0u ? "COMPLETE" : "INCOMPLETE";
}

int cg_server_summary_write(const cg_server_summary_t *s, const char *path, int do_fsync)
{
    cg_json_t j;
    cg_reasons_t r;
    const char *status = cg_server_status(s, &r);
    cg_json_begin(&j);
    cg_json_str(&j, "schema", "chronogate.server_summary/3");
    cg_json_str(&j, "run_id", s->run_id);
    cg_json_str(&j, "mode", s->mode);
    cg_json_str(&j, "status", status);
    cg_json_str_array(&j, "reasons", r.items, r.n);
    cg_json_str(&j, "stop_reason", s->stop_reason);
    cg_json_str(&j, "capacity_envelope", s->capacity_envelope != NULL ? s->capacity_envelope : "UNDECLARED");
    cg_json_str(&j, "config_sha256", s->config_sha256);
    cg_json_str(&j, "config_digest", s->config_digest);
    cg_json_u64(&j, "config_mismatches", s->config_mismatches);
    cg_json_u64(&j, "duplicate_requests", s->duplicate_requests);
    cg_json_u64(&j, "sessions", s->sessions);
    cg_json_u64(&j, "batches", s->batches);
    cg_json_u64(&j, "busy_batches", s->busy_batches);
    cg_json_u64(&j, "frames_received", s->frames_received);
    cg_json_u64(&j, "frames_accepted", s->frames_accepted);
    cg_json_u64(&j, "frames_rejected", s->frames_rejected);
    cg_json_u64(&j, "events_total", s->events_total);
    cg_json_u64(&j, "anomalies_total", s->anomalies_total);
    cg_json_u64(&j, "log_events_written", s->log_events_written);
    cg_json_u64(&j, "log_batches_written", s->log_batches_written);
    cg_json_u64(&j, "log_events_dropped", s->log_events_dropped);
    cg_json_u64(&j, "log_batches_dropped", s->log_batches_dropped);
    cg_json_u64(&j, "log_windows_written", s->log_windows_written);
    cg_json_u64(&j, "log_windows_dropped", s->log_windows_dropped);
    cg_json_u64(&j, "windows_closed", s->windows_closed);
    for (uint32_t k = 0; k < (uint32_t)CG_WSTATUS_COUNT; ++k) {
        char key[48];
        (void)snprintf(key, sizeof(key), "windows_status_%s", cg_window_status_name(k));
        cg_json_u64(&j, key, s->windows_by_status[k]);
    }
    for (uint32_t k = 0; k < (uint32_t)CG_CLOSE_COUNT; ++k) {
        char key[48];
        (void)snprintf(key, sizeof(key), "windows_reason_%s", cg_close_reason_name(k));
        cg_json_u64(&j, key, s->windows_by_reason[k]);
    }
    for (uint32_t k = 0; k < (uint32_t)CG_EVIDENCE_COUNT; ++k) {
        char key[48];
        (void)snprintf(key, sizeof(key), "windows_evidence_%s", cg_evidence_name(k));
        cg_json_u64(&j, key, s->windows_by_evidence[k]);
    }
    for (uint32_t k = 0; k < (uint32_t)CG_VERDICT_COUNT; ++k) {
        char key[48];
        (void)snprintf(key, sizeof(key), "windows_verdict_%s", cg_verdict_name(k));
        cg_json_u64(&j, key, s->windows_by_verdict[k]);
    }
    cg_json_u64(&j, "samples_evicted", s->samples_evicted);
    for (uint32_t k = 0; k < CG_LOSS_REASONS; ++k) {
        char key[48];
        (void)snprintf(key, sizeof(key), "samples_lost_%s", cg_loss_reason_name(k));
        cg_json_u64(&j, key, s->samples_lost[k]);
    }
    cg_json_u64(&j, "ledger_merges", s->ledger_merges);
    cg_json_u64(&j, "ref_contract_violations", s->ref_contract_violations);
    cg_json_u64(&j, "io_errno", (uint64_t)(s->io_errno < 0 ? 0 : s->io_errno));
    cg_json_bool(&j, "log_close_ok", s->log_close_ok);
    cg_json_bool(&j, "fsync", s->fsync_enabled);
    cg_json_u64(&j, "reply_errors", s->reply_errors);
    cg_json_u64(&j, "system_messages", s->system_messages);
    cg_json_bool(&j, "timer_ok", s->timer_ok);
    cg_json_u64(&j, "ticks", s->ticks);
    cg_json_u64(&j, "late_ticks", s->late_ticks);
    cg_json_u64(&j, "tick_interval_max_ns", s->tick_interval_max_ns);
    cg_json_u64(&j, "ticks_compressed", s->ticks_compressed);
    cg_json_u64(&j, "drain_count", s->drain_count);
    cg_json_u64(&j, "drain_ns_total", s->drain_ns_total);
    cg_json_u64(&j, "drain_ns_max", s->drain_ns_max);
    cg_json_u64(&j, "drain_budget_ns", s->drain_budget_ns);
    cg_json_u64(&j, "drain_over_budget", s->drain_over_budget);
    {
        static const char *const names[CG_DRAIN_BUCKETS] = {
            "drain_le_10us", "drain_le_100us", "drain_le_1ms", "drain_le_10ms", "drain_le_100ms", "drain_gt_100ms"
        };
        for (uint32_t k = 0; k < CG_DRAIN_BUCKETS; ++k) cg_json_u64(&j, names[k], s->drain_hist[k]);
    }
    cg_json_u64(&j, "clock_errors", s->clock_errors);
    cg_json_u64(&j, "pending_windows_max", s->pending_windows_max);
    cg_json_u64(&j, "core_static_bytes", s->core_static_bytes);
    cg_json_u64(&j, "log_static_bytes", s->log_static_bytes);
    cg_json_end(&j);
    return cg_json_write_file(&j, path, do_fsync);
}

void cg_server_summary_from_counters(cg_server_summary_t *s, const struct cg_core_stats_s *core,
                                     const struct cg_log_s *log)
{
    if (core != NULL) {
        s->batches = core->batches;
        s->busy_batches = core->busy_batches;
        s->frames_received = core->frames_received;
        s->frames_accepted = core->frames_accepted;
        s->frames_rejected = core->frames_rejected;
        s->events_total = core->events_total;
        s->anomalies_total = core->anomalies_total;
        s->windows_closed = core->windows_closed;
        memcpy(s->windows_by_status, core->windows_by_status, sizeof(s->windows_by_status));
        memcpy(s->windows_by_reason, core->windows_by_reason, sizeof(s->windows_by_reason));
        s->samples_evicted = core->samples_evicted;
        memcpy(s->windows_by_evidence, core->windows_by_evidence, sizeof(s->windows_by_evidence));
        memcpy(s->windows_by_verdict, core->windows_by_verdict, sizeof(s->windows_by_verdict));
        memcpy(s->samples_lost, core->samples_lost, sizeof(s->samples_lost));
        s->ledger_merges = core->ledger_merges;
        s->ref_contract_violations = core->ref_contract_violations;
    }
    if (log != NULL) {
        s->log_events_written = log->ev_written;
        s->log_batches_written = log->b_written;
        s->log_windows_written = log->w_written;
        s->log_events_dropped = log->ev_dropped;
        s->log_batches_dropped = log->b_dropped;
        s->log_windows_dropped = log->w_dropped;
        s->io_errno = log->io_errno;
    }
}

/* ---------------- client ---------------- */

const char *cg_client_status(const cg_client_summary_t *c, cg_reasons_t *r)
{
    r->n = 0;
    if (c->startup_error) cg_reasons_add(r, "startup_error");
    if (!c->connected) cg_reasons_add(r, "not_connected");
    if (c->connected && !c->hello_ok) cg_reasons_add(r, "hello_failed");
    if (c->interrupted) cg_reasons_add(r, "interrupted");
    if (c->deadline_exceeded) cg_reasons_add(r, "run_deadline_exceeded");
    if (c->ipc_timeouts != 0u) cg_reasons_add(r, "ipc_timeout");
    if (c->ipc_errors != 0u) cg_reasons_add(r, "ipc_error");
    if (c->protocol_errors != 0u) cg_reasons_add(r, "protocol_error");
    if (c->clock_errors != 0u) cg_reasons_add(r, "clock_error");
    if (c->dropped_batches != 0u) cg_reasons_add(r, "batches_dropped_after_busy");
    if (c->frames_sent != c->frames_planned) cg_reasons_add(r, "not_all_frames_sent");
    if (c->frames_accepted + c->frames_rejected != c->frames_sent) cg_reasons_add(r, "ack_count_mismatch");
    if (!c->flush_ok) cg_reasons_add(r, "flush_failed");
    if (c->flush_ok && !c->flush_logs_drained) cg_reasons_add(r, "server_logs_not_drained");
    if (!c->stats_ok) cg_reasons_add(r, "stats_failed");
    if (!c->ipc_log_ok) cg_reasons_add(r, "client_log_error");

    if (c->startup_error || (c->connected && !c->hello_ok) || !c->connected || c->clock_errors != 0u) return "ERROR";
    if (c->interrupted) return "INTERRUPTED";
    if (c->deadline_exceeded) return "TIMEOUT";
    return r->n == 0u ? "COMPLETE" : "INCOMPLETE";
}

int cg_client_summary_write(const cg_client_summary_t *c, const char *path, int do_fsync)
{
    cg_json_t j;
    cg_reasons_t r;
    const char *status = cg_client_status(c, &r);
    cg_json_begin(&j);
    cg_json_str(&j, "schema", "chronogate.client_summary/3");
    cg_json_str(&j, "run_id", c->run_id);
    cg_json_str(&j, "mode", c->mode);
    cg_json_str(&j, "status", status);
    cg_json_str_array(&j, "reasons", r.items, r.n);
    cg_json_str(&j, "config_sha256", c->config_sha256);
    cg_json_str(&j, "config_digest", c->config_digest);
    cg_json_str(&j, "scenario_sha256", c->scenario_sha256);
    cg_json_u64(&j, "frames_planned", c->frames_planned);
    cg_json_u64(&j, "frames_sent", c->frames_sent);
    cg_json_u64(&j, "frames_accepted", c->frames_accepted);
    cg_json_u64(&j, "frames_rejected", c->frames_rejected);
    cg_json_u64(&j, "batches", c->batches);
    cg_json_u64(&j, "batch_attempts", c->batch_attempts);
    cg_json_u64(&j, "busy_replies", c->busy_replies);
    cg_json_u64(&j, "retry_attempts", c->retry_attempts);
    cg_json_u64(&j, "skipped_operations", c->skipped_operations);
    cg_json_u64(&j, "failed_operations", c->failed_operations);
    cg_json_str(&j, "outcome", c->outcome != NULL ? c->outcome : "NOT_RECORDED");
    cg_json_u64(&j, "dropped_batches", c->dropped_batches);
    cg_json_u64(&j, "ipc_timeouts", c->ipc_timeouts);
    cg_json_u64(&j, "ipc_errors", c->ipc_errors);
    cg_json_u64(&j, "protocol_errors", c->protocol_errors);
    cg_json_u64(&j, "clock_errors", c->clock_errors);
    cg_json_bool(&j, "flush_ok", c->flush_ok);
    cg_json_bool(&j, "flush_logs_drained", c->flush_logs_drained);
    cg_json_u64(&j, "flush_windows_closed", c->flush_windows_closed);
    cg_json_bool(&j, "stats_ok", c->stats_ok);
    cg_json_u64(&j, "stats_frames_received", c->stats_frames_received);
    cg_json_u64(&j, "stats_anomalies", c->stats_anomalies);
    cg_json_bool(&j, "ipc_log_ok", c->ipc_log_ok);
    cg_json_end(&j);
    return cg_json_write_file(&j, path, do_fsync);
}
