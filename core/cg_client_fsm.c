#include "cg_client_fsm.h"

#include <stdio.h>
#include <string.h>

#include "cg_client.h"
#include "cg_dispatch.h"

#define MS_NS UINT64_C(1000000)

const char *cg_client_state_name(cg_client_state_t s)
{
    static const char *const n[CG_CS_COUNT] = { "CONNECTING", "HELLO", "SCHEDULE", "SEND", "BUSY_RETRY", "FLUSH",
                                                "STATS", "DONE", "ABORT", "UNKNOWN_OUTCOME" };
    return (unsigned)s < (unsigned)CG_CS_COUNT ? n[s] : "INVALID";
}

const char *cg_client_outcome_name(cg_client_outcome_t o)
{
    static const char *const n[CG_OUT_COUNT] = { "COMPLETE", "INCOMPLETE", "STRICT_STOP", "DEADLINE", "CLOCK_ERROR",
                                                 "UNKNOWN_OUTCOME", "PROTOCOL_ERROR", "INTERRUPTED", "CONNECT_FAILED",
                                                 "HELLO_FAILED", "SOURCE_ERROR" };
    return (unsigned)o < (unsigned)CG_OUT_COUNT ? n[o] : "INVALID";
}

static void enter(cg_client_t *c, cg_client_state_t s)
{
    c->state = s;
    if (c->trace_len < CG_CLIENT_TRACE) c->trace[c->trace_len] = s;
    c->trace_len++;
}

/* Reads the clock; a failed read or a clock that goes backwards is a clock error (P0-06). */
static int now_of(cg_client_t *c, const cg_client_io_t *io, uint64_t *t)
{
    if (io->now(io->ctx, t) != 0 || (c->has_now && *t < c->last_now_ns)) {
        c->sum->clock_errors++;
        return -1;
    }
    c->last_now_ns = *t;
    c->has_now = 1;
    return 0;
}

static int stop_requested(const cg_client_io_t *io)
{
    return io->stop_requested != NULL && io->stop_requested(io->ctx) != 0;
}

static void count_io_failure(cg_client_summary_t *s, cg_io_result_t r)
{
    if (r == CG_IO_SEND_TIMEOUT || r == CG_IO_REPLY_TIMEOUT) s->ipc_timeouts++;
    else s->ipc_errors++;
}

/* Does the run deadline (not a phase) prevent an IPC of ipc_timeout from starting? */
static int run_deadline_hit(const cg_client_params_t *p, uint64_t now)
{
    const uint64_t min_ns = p->ipc_timeout_ns < MS_NS ? p->ipc_timeout_ns : MS_NS;
    return now >= p->run_deadline_ns || p->run_deadline_ns - now < min_ns;
}

static cg_client_outcome_t finish(cg_client_t *c, cg_client_outcome_t o)
{
    c->outcome = o;
    c->sum->skipped_operations += c->controls_left;   /* control requests never reached */
    c->controls_left = 0;
    c->sum->outcome = cg_client_outcome_name(o);
    if (o == CG_OUT_DEADLINE) c->sum->deadline_exceeded = 1;
    if (o == CG_OUT_INTERRUPTED) c->sum->interrupted = 1;
    enter(c, o == CG_OUT_COMPLETE || o == CG_OUT_INCOMPLETE ? CG_CS_DONE
             : o == CG_OUT_UNKNOWN_OUTCOME ? CG_CS_UNKNOWN_OUTCOME : CG_CS_ABORT);
    return o;
}

typedef enum { STEP_NEXT = 0, STEP_STOP } step_t;

/* One control request (FLUSH or STATS). Returns 1 if it succeeded; *unknown = 1 after an unknown
 * outcome (nothing further may be sent). */
static int control(cg_client_t *c, const cg_client_params_t *p, const cg_client_io_t *io, cg_budget_t *b,
                   uint16_t type, int *unknown)
{
    cg_control_msg_wire_t msg;
    union { cg_flush_ack_wire_t flush; cg_stats_reply_wire_t stats; } rep;
    uint64_t now = 0, tmo = 0;
    size_t len = 0;
    cg_io_result_t r;
    cg_ack_kind_t k;
    if (c->controls_left > 0u) c->controls_left--;
    if (now_of(c, io, &now) != 0) { *unknown = 1; c->sum->skipped_operations++; return 0; }
    if (cg_budget_ipc(b, now, p->ipc_timeout_ns, &tmo) != CG_BUDGET_OK) { c->sum->skipped_operations++; return 0; }
    memset(&rep, 0, sizeof(rep));
    cg_build_request_header(&msg.header, type, sizeof(msg), 0, 0);
    r = io->call(io->ctx, &msg, sizeof(msg), &rep, sizeof(rep), tmo, &len);
    if (r != CG_IO_OK) {
        count_io_failure(c->sum, r);
        c->sum->failed_operations++;
        *unknown = 1;
        return 0;
    }
    if (type == CG_MSG_FLUSH) {
        k = cg_check_flush_ack(&rep.flush, len, c->why, sizeof(c->why));
        if (k == CG_ACK_OK) {
            c->sum->flush_ok = 1;
            c->sum->flush_logs_drained = (rep.flush.flush_flags & CG_FLUSH_LOGS_DRAINED) != 0u;
            c->sum->flush_windows_closed = rep.flush.windows_closed;
        }
    } else {
        k = cg_check_stats_reply(&rep.stats, len, c->why, sizeof(c->why));
        if (k == CG_ACK_OK) {
            c->sum->stats_ok = 1;
            c->sum->stats_frames_received = rep.stats.frames_received;
            c->sum->stats_anomalies = rep.stats.anomalies_total;
        }
    }
    if (k != CG_ACK_OK) {
        c->sum->protocol_errors++;
        c->sum->failed_operations++;
        return 0;
    }
    return 1;
}

/* Sends one logical batch until it is acknowledged, given up, or the run ends. */
static step_t send_batch(cg_client_t *c, const cg_client_params_t *p, const cg_client_io_t *io, cg_budget_t *b,
                         cg_frame_batch_wire_t *msg, uint32_t n, uint64_t send_offset, cg_client_outcome_t *out)
{
    const size_t bytes = CG_BATCH_PREFIX_BYTES + (size_t)n * sizeof(cg_frame_wire_t);
    cg_build_request_header(&msg->header, CG_MSG_FRAME_BATCH, (uint32_t)bytes, n, sizeof(cg_frame_wire_t));
    c->sum->batches++;
    msg->info.request_id = c->sum->batches;   /* P1-04: one id per logical batch, kept across retries */
    msg->info.attempt = 0;
    msg->info.reserved0 = 0;
    cg_budget_clear_phase(b);                  /* the first send is not a BUSY retry */
    for (;;) {
        cg_batch_ack_wire_t ack;
        cg_client_attempt_t a;
        uint64_t ts = 0, te = 0, tmo = 0, pause = 0;
        size_t len = 0;
        cg_ack_kind_t k;
        cg_send_step_t step;
        enter(c, CG_CS_SEND);
        if (stop_requested(io)) { *out = CG_OUT_INTERRUPTED; return STEP_STOP; }   /* never retry after a stop */
        if (now_of(c, io, &ts) != 0) { *out = CG_OUT_CLOCK_ERROR; return STEP_STOP; }
        if (cg_budget_ipc(b, ts, p->ipc_timeout_ns, &tmo) != CG_BUDGET_OK) {
            if (run_deadline_hit(p, ts)) { *out = CG_OUT_DEADLINE; return STEP_STOP; }
            c->sum->dropped_batches++;        /* this batch's BUSY budget is spent */
            if (p->stop_on_busy) { *out = CG_OUT_STRICT_STOP; return STEP_STOP; }
            return STEP_NEXT;
        }
        msg->info.attempt++;
        if (msg->info.attempt > 1u) c->sum->retry_attempts++;
        memset(&ack, 0, sizeof(ack));
        a.io = io->call(io->ctx, msg, bytes, &ack, sizeof(ack), tmo, &len);
        c->sum->batch_attempts++;
        if (now_of(c, io, &te) != 0) te = ts;  /* the outcome may be known, the measurement is not */
        a.request_id = msg->info.request_id;
        a.attempt = msg->info.attempt;
        a.frames = n;
        a.send_offset_ns = send_offset;
        a.start_ns = ts;
        a.end_ns = te;
        a.ack = a.io == CG_IO_OK ? &ack : NULL;
        if (io->on_attempt != NULL) io->on_attempt(io->ctx, &a);
        /* One portable transition decides after every attempt (cg_after_attempt, shared with
         * cg_replay): only an explicit BUSY permits resending; an unknown outcome never does. */
        k = a.io == CG_IO_OK ? cg_check_batch_ack(&ack, len, n, msg->info.request_id, msg->info.attempt,
                                                   c->why, sizeof(c->why))
                             : CG_ACK_INVALID;
        if (a.io == CG_IO_OK && k == CG_ACK_BUSY) c->sum->busy_replies++;
        step = cg_after_attempt(b, a.io == CG_IO_OK, k, c->sum->clock_errors == 0u, te, msg->info.attempt,
                                p->retries, p->busy_limit,
                                cg_busy_pause(p->retry_pause_ns, p->retry_pause_max_ns, msg->info.attempt), &pause);
        switch (step) {
        case CG_SEND_UNKNOWN_OUTCOME:
            /* the batch may have been committed; never resend (audit P0-03) */
            count_io_failure(c->sum, a.io);
            *out = CG_OUT_UNKNOWN_OUTCOME;
            return STEP_STOP;
        case CG_SEND_DONE:
            /* a confirmed OK is accounted even if the clock failed; the run still stops on it */
            c->sum->frames_sent += n;
            c->sum->frames_accepted += ack.accepted_frames;
            c->sum->frames_rejected += ack.rejected_frames;
            if (c->sum->clock_errors != 0u) { *out = CG_OUT_CLOCK_ERROR; return STEP_STOP; }
            return STEP_NEXT;
        case CG_SEND_CLOCK_ERROR:
            *out = CG_OUT_CLOCK_ERROR;
            return STEP_STOP;
        case CG_SEND_PROTOCOL_ERROR:
            c->sum->protocol_errors++;
            *out = CG_OUT_PROTOCOL_ERROR;
            return STEP_STOP;
        case CG_SEND_EXHAUSTED:
            enter(c, CG_CS_BUSY_RETRY);
            if (te >= p->run_deadline_ns) { *out = CG_OUT_DEADLINE; return STEP_STOP; }
            c->sum->dropped_batches++;
            if (p->stop_on_busy) { *out = CG_OUT_STRICT_STOP; return STEP_STOP; }
            return STEP_NEXT;
        case CG_SEND_RETRY:
            enter(c, CG_CS_BUSY_RETRY);
            break;
        }
        if (pause != 0u && io->sleep_until(io->ctx, te + pause) != 0) {
            c->sum->clock_errors++;
            *out = CG_OUT_CLOCK_ERROR;
            return STEP_STOP;
        }
    }
}

cg_client_outcome_t cg_client_run(cg_client_t *c, cg_client_summary_t *sum, const cg_client_params_t *p,
                                  const cg_client_io_t *io)
{
    cg_budget_t budget;
    cg_frame_batch_wire_t msg;
    uint64_t now = 0;
    memset(c, 0, sizeof(*c));
    c->sum = sum;
    c->controls_left = 2u;
    cg_budget_init(&budget, p->run_deadline_ns);

    /* CONNECTING */
    enter(c, CG_CS_CONNECTING);
    for (uint32_t i = 1;; ++i) {
        uint64_t tmo = 0;
        cg_io_result_t r;
        if (stop_requested(io)) return finish(c, CG_OUT_INTERRUPTED);
        if (now_of(c, io, &now) != 0) return finish(c, CG_OUT_CLOCK_ERROR);
        if (cg_budget_ipc(&budget, now, p->ipc_timeout_ns, &tmo) != CG_BUDGET_OK) return finish(c, CG_OUT_DEADLINE);
        r = io->connect(io->ctx, tmo);
        if (r == CG_IO_OK) { sum->connected = 1; break; }
        if (r != CG_IO_NOT_FOUND || i >= p->connect_attempts) {
            if (r != CG_IO_NOT_FOUND) count_io_failure(sum, r);
            return finish(c, CG_OUT_CONNECT_FAILED);
        }
        if (cg_budget_sleep_target(&budget, now, now + p->connect_pause_ns) != CG_BUDGET_OK) return finish(c, CG_OUT_DEADLINE);
        if (io->sleep_until(io->ctx, now + p->connect_pause_ns) != 0) {
            sum->clock_errors++;
            return finish(c, CG_OUT_CLOCK_ERROR);
        }
    }

    /* HELLO */
    enter(c, CG_CS_HELLO);
    {
        cg_hello_msg_wire_t hello;
        cg_hello_ack_wire_t ack;
        uint64_t tmo = 0;
        size_t len = 0;
        cg_io_result_t r;
        if (now_of(c, io, &now) != 0) return finish(c, CG_OUT_CLOCK_ERROR);
        if (cg_budget_ipc(&budget, now, p->ipc_timeout_ns, &tmo) != CG_BUDGET_OK) return finish(c, CG_OUT_DEADLINE);
        memset(&hello, 0, sizeof(hello));
        memset(&ack, 0, sizeof(ack));
        cg_build_request_header(&hello.header, CG_MSG_HELLO, sizeof(hello), 0, 0);
        hello.hello.min_protocol_version = CG_PROTOCOL_VERSION;
        hello.hello.max_protocol_version = CG_PROTOCOL_VERSION;
        memcpy(hello.hello.config_digest, p->config_digest, CG_DIGEST_BYTES);
        r = io->call(io->ctx, &hello, sizeof(hello), &ack, sizeof(ack), tmo, &len);
        if (r != CG_IO_OK) {
            count_io_failure(sum, r);
            return finish(c, CG_OUT_HELLO_FAILED);
        }
        if (cg_check_hello_ack(&ack, len, p->config_digest, c->why, sizeof(c->why)) != CG_ACK_OK)
            return finish(c, CG_OUT_HELLO_FAILED);
        sum->hello_ok = 1;
    }

    /* SCHEDULE / SEND / BUSY_RETRY */
    for (;;) {
        cg_client_outcome_t out = CG_OUT_COMPLETE;
        uint64_t offset = 0, target;
        uint32_t n = 0;
        int got;
        enter(c, CG_CS_SCHEDULE);
        cg_budget_clear_phase(&budget);        /* a batch's BUSY phase ends with the batch */
        if (stop_requested(io)) return finish(c, CG_OUT_INTERRUPTED);
        got = io->next_batch(io->ctx, &msg, &n, &offset);
        if (got == 0) break;
        if (got < 0 || n == 0u || n > CG_MAX_BATCH) return finish(c, CG_OUT_SOURCE_ERROR);
        if (now_of(c, io, &now) != 0) return finish(c, CG_OUT_CLOCK_ERROR);
        if (!p->paced) target = now;
        else if (offset > UINT64_MAX - p->schedule_origin_ns) return finish(c, CG_OUT_SOURCE_ERROR);
        else target = p->schedule_origin_ns + offset;
        /* T24: never start a sleep towards a send time beyond the deadline */
        if (cg_budget_sleep_target(&budget, now, target) != CG_BUDGET_OK) return finish(c, CG_OUT_DEADLINE);
        if (target > now && io->sleep_until(io->ctx, target) != 0) {
            sum->clock_errors++;
            return finish(c, CG_OUT_CLOCK_ERROR);
        }
        if (send_batch(c, p, io, &budget, &msg, n, offset, &out) == STEP_STOP) return finish(c, out);
    }

    /* FLUSH, then STATS, with what is left of the control phase and of the run */
    {
        int unknown = 0;
        if (now_of(c, io, &now) != 0) return finish(c, CG_OUT_CLOCK_ERROR);
        cg_budget_set_phase(&budget, now, cg_limit_after(p->control_limit_ns));
        enter(c, CG_CS_FLUSH);
        (void)control(c, p, io, &budget, CG_MSG_FLUSH, &unknown);
        if (unknown) /* no STATS after an unknown outcome (finish counts it as skipped) */
            return finish(c, sum->clock_errors != 0u ? CG_OUT_CLOCK_ERROR : CG_OUT_UNKNOWN_OUTCOME);
        enter(c, CG_CS_STATS);
        (void)control(c, p, io, &budget, CG_MSG_GET_STATS, &unknown);
        if (unknown) return finish(c, sum->clock_errors != 0u ? CG_OUT_CLOCK_ERROR : CG_OUT_UNKNOWN_OUTCOME);
    }
    if (sum->dropped_batches != 0u || !sum->flush_ok || !sum->stats_ok || sum->failed_operations != 0u ||
        sum->skipped_operations != 0u)
        return finish(c, CG_OUT_INCOMPLETE);
    return finish(c, CG_OUT_COMPLETE);
}
