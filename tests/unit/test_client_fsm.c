/* V3.3 stage C: the portable client automaton against a fake clock and a scripted transport.
 * Each case writes down the expected outcome, counters and state sequence before running. */
#include <string.h>

#include "cg_client_fsm.h"
#include "cg_dispatch.h"
#include "cg_test.h"

#define MS UINT64_C(1000000)
#define S  UINT64_C(1000000000)

/* one scripted transport step: the result of a call, and how long it takes */
typedef enum { R_OK = 0, R_BUSY, R_BAD, R_REFUSE, R_SEND_TMO, R_REPLY_TMO, R_TRANSPORT } reply_t;
typedef struct { reply_t r; uint64_t takes_ns; } step_t;

typedef struct {
    uint64_t clock;
    int clock_fail_at;            /* the n-th clock read fails (0 = never) */
    int clock_back_at;            /* the n-th clock read goes back by 1 ns */
    int reads;
    int connect_not_found;        /* connect returns NOT_FOUND this many times */
    const step_t *script;         /* data and control calls after HELLO, in order */
    unsigned n_script, pos;
    unsigned batches_left;
    uint64_t batch_gap_ns;
    unsigned sent_batches;
    int stop_after_batches;       /* stop requested once this many batches went out (0 = never) */
    uint64_t sleeps_total;
    uint8_t digest[CG_DIGEST_BYTES];
    unsigned attempts_logged;
} fake_t;

static int f_now(void *ctx, uint64_t *t)
{
    fake_t *f = (fake_t *)ctx;
    f->reads++;
    if (f->clock_fail_at != 0 && f->reads == f->clock_fail_at) return -1;
    *t = f->clock;
    if (f->clock_back_at != 0 && f->reads == f->clock_back_at) *t = f->clock - 1u;
    return 0;
}

static int f_sleep(void *ctx, uint64_t target)
{
    fake_t *f = (fake_t *)ctx;
    if (target > f->clock) { f->sleeps_total += target - f->clock; f->clock = target; }
    return 0;
}

static cg_io_result_t f_connect(void *ctx, uint64_t tmo)
{
    fake_t *f = (fake_t *)ctx;
    (void)tmo;
    if (f->connect_not_found > 0) { f->connect_not_found--; return CG_IO_NOT_FOUND; }
    return CG_IO_OK;
}

static void hdr(cg_reply_header_wire_t *h, uint16_t type, uint32_t status, size_t size)
{
    memset(h, 0, sizeof(*h));
    h->message_type = type;
    h->schema_version = CG_SCHEMA_VERSION;
    h->status = status;
    h->total_bytes = (uint32_t)size;
}

static cg_io_result_t f_call(void *ctx, const void *req, size_t req_len, void *rep, size_t cap, uint64_t tmo, size_t *len)
{
    fake_t *f = (fake_t *)ctx;
    cg_message_header_wire_t h;
    step_t st = { R_OK, 0 };
    (void)req_len; (void)tmo;
    memcpy(&h, req, sizeof(h));
    if (h.message_type != CG_MSG_HELLO) {
        if (f->pos < f->n_script) st = f->script[f->pos];
        f->pos++;
    }
    f->clock += st.takes_ns;
    if (st.r == R_SEND_TMO) return CG_IO_SEND_TIMEOUT;
    if (st.r == R_REPLY_TMO) return CG_IO_REPLY_TIMEOUT;
    if (st.r == R_TRANSPORT) return CG_IO_TRANSPORT;
    memset(rep, 0, cap);
    if (h.message_type == CG_MSG_HELLO) {
        cg_hello_ack_wire_t *a = (cg_hello_ack_wire_t *)rep;
        hdr(&a->header, CG_REPLY_HELLO_ACK, CG_STATUS_OK, sizeof(*a));
        a->negotiated_version = CG_PROTOCOL_VERSION;
        a->max_batch = CG_MAX_BATCH;
        a->max_wire_bytes = (uint32_t)CG_MAX_WIRE_BYTES;
        memcpy(a->config_digest, f->digest, CG_DIGEST_BYTES);
        *len = sizeof(*a);
    } else if (h.message_type == CG_MSG_FRAME_BATCH) {
        const cg_frame_batch_wire_t *m = (const cg_frame_batch_wire_t *)req;
        cg_batch_ack_wire_t *a = (cg_batch_ack_wire_t *)rep;
        hdr(&a->header, CG_REPLY_BATCH_ACK, st.r == R_BUSY ? CG_STATUS_BUSY : CG_STATUS_OK, sizeof(*a));
        a->request_id = m->info.request_id;
        a->attempt = st.r == R_BAD ? m->info.attempt + 1u : m->info.attempt;
        a->accepted_frames = st.r == R_BUSY ? 0u : h.frame_count;
        a->queue_capacity = 256;
        *len = sizeof(*a);
    } else if (h.message_type == CG_MSG_FLUSH) {
        cg_flush_ack_wire_t *a = (cg_flush_ack_wire_t *)rep;
        hdr(&a->header, CG_REPLY_FLUSH_ACK, st.r == R_REFUSE ? CG_STATUS_INTERNAL : CG_STATUS_OK, sizeof(*a));
        a->flush_flags = CG_FLUSH_CORE_DONE | CG_FLUSH_LOGS_DRAINED;
        *len = sizeof(*a);
    } else {
        cg_stats_reply_wire_t *a = (cg_stats_reply_wire_t *)rep;
        hdr(&a->header, CG_REPLY_STATS, CG_STATUS_OK, sizeof(*a));
        a->queue_capacity = 256;
        *len = sizeof(*a);
    }
    return CG_IO_OK;
}

static int f_next(void *ctx, cg_frame_batch_wire_t *msg, uint32_t *n, uint64_t *offset)
{
    fake_t *f = (fake_t *)ctx;
    (void)msg;
    if (f->batches_left == 0u) return 0;
    *offset = (uint64_t)f->sent_batches * f->batch_gap_ns;
    f->batches_left--;
    f->sent_batches++;
    *n = 1;
    return 1;
}

static void f_attempt(void *ctx, const cg_client_attempt_t *a)
{
    fake_t *f = (fake_t *)ctx;
    (void)a;
    f->attempts_logged++;
}

static int f_stop(void *ctx)
{
    const fake_t *f = (const fake_t *)ctx;
    return f->stop_after_batches != 0 && f->sent_batches >= (unsigned)f->stop_after_batches;
}

static cg_client_io_t io_for(fake_t *f)
{
    cg_client_io_t io;
    io.ctx = f;
    io.now = f_now;
    io.sleep_until = f_sleep;
    io.connect = f_connect;
    io.call = f_call;
    io.next_batch = f_next;
    io.on_attempt = f_attempt;
    io.stop_requested = f_stop;
    return io;
}

static cg_client_params_t params(fake_t *f)
{
    cg_client_params_t p;
    memset(&p, 0, sizeof(p));
    p.run_deadline_ns = UINT64_MAX;
    p.schedule_origin_ns = f->clock;
    p.paced = 1;
    p.connect_attempts = 3;
    p.connect_pause_ns = 100 * MS;
    p.ipc_timeout_ns = 2 * S;
    p.busy_limit = cg_limit_after(S);
    p.retries = 20;
    p.retry_pause_ns = MS;
    p.control_limit_ns = 6 * S;
    p.config_digest = f->digest;
    return p;
}

static fake_t fake(const step_t *script, unsigned n, unsigned batches)
{
    fake_t f;
    memset(&f, 0, sizeof(f));
    f.clock = 10 * S;
    f.script = script;
    f.n_script = n;
    f.batches_left = batches;
    f.batch_gap_ns = 10 * MS;
    memset(f.digest, 0x5a, sizeof(f.digest));
    return f;
}

static int trace_is(const cg_client_t *c, const cg_client_state_t *want, uint32_t n)
{
    if (c->trace_len != n) return 0;
    for (uint32_t i = 0; i < n; ++i) if (c->trace[i] != want[i]) return 0;
    return 1;
}

static void test_complete(void)
{
    static const step_t sc[] = { { R_OK, MS }, { R_OK, MS }, { R_OK, MS }, { R_OK, MS }, { R_OK, MS } };
    static const cg_client_state_t want[] = { CG_CS_CONNECTING, CG_CS_HELLO, CG_CS_SCHEDULE, CG_CS_SEND, CG_CS_SCHEDULE,
                                              CG_CS_SEND, CG_CS_SCHEDULE, CG_CS_SEND, CG_CS_SCHEDULE, CG_CS_FLUSH,
                                              CG_CS_STATS, CG_CS_DONE };
    fake_t f = fake(sc, 5, 3);
    cg_client_t c;
    cg_client_summary_t s;
    cg_client_params_t p = params(&f);
    cg_client_io_t io = io_for(&f);
    memset(&s, 0, sizeof(s));
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_COMPLETE);
    CHECK(trace_is(&c, want, sizeof(want) / sizeof(want[0])));
    CHECK_EQ_U64(s.batches, 3);
    CHECK_EQ_U64(s.batch_attempts, 3);
    CHECK_EQ_U64(s.frames_sent, 3);
    CHECK_EQ_U64(s.flush_ok && s.stats_ok && s.hello_ok && s.connected, 1);
    CHECK_EQ_U64(s.skipped_operations + s.failed_operations, 0);
    CHECK_EQ_U64(f.attempts_logged, 3);
    CHECK(strcmp(s.outcome, "COMPLETE") == 0);
}

/* the first send times out: unknown outcome, never resent, FLUSH and STATS skipped */
static void test_first_send_timeout(void)
{
    static const step_t sc[] = { { R_REPLY_TMO, 2 * S } };
    fake_t f = fake(sc, 1, 3);
    cg_client_t c;
    cg_client_summary_t s;
    cg_client_params_t p = params(&f);
    cg_client_io_t io = io_for(&f);
    memset(&s, 0, sizeof(s));
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_UNKNOWN_OUTCOME);
    CHECK_EQ_U64(c.state, CG_CS_UNKNOWN_OUTCOME);
    CHECK_EQ_U64(s.batch_attempts, 1);
    CHECK_EQ_U64(s.retry_attempts, 0);
    CHECK_EQ_U64(s.ipc_timeouts, 1);
    CHECK_EQ_U64(s.skipped_operations, 2);
    CHECK_EQ_U64(s.failed_operations, 0);
    CHECK_EQ_U64(f.pos, 1);                       /* nothing else was sent */
}

/* BUSY with a zero BUSY budget: no retry; the batch is dropped (or the run stops under strict) */
static void test_busy_budget_zero(void)
{
    static const step_t sc[] = { { R_BUSY, MS }, { R_OK, MS }, { R_OK, MS }, { R_OK, MS } };
    for (int strict = 0; strict < 2; ++strict) {
        fake_t f = fake(sc, 4, 2);
        cg_client_t c;
        cg_client_summary_t s;
        cg_client_params_t p = params(&f);
        cg_client_io_t io = io_for(&f);
        memset(&s, 0, sizeof(s));
        p.busy_limit = cg_limit_after(0);
        p.stop_on_busy = strict;
        CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), (strict ? CG_OUT_STRICT_STOP : CG_OUT_INCOMPLETE));
        CHECK_EQ_U64(s.busy_replies, 1);
        CHECK_EQ_U64(s.retry_attempts, 0);
        CHECK_EQ_U64(s.dropped_batches, 1);
        CHECK_EQ_U64(s.batch_attempts, (strict ? 1 : 2));
        CHECK_EQ_U64(s.skipped_operations, (strict ? 2 : 0));
        CHECK_EQ_U64(s.busy_replies, s.retry_attempts + s.dropped_batches);
    }
}

/* a zero retry pause is a valid immediate retry; UNLIMITED BUSY time is bounded by --retries */
static void test_zero_pause_and_retries(void)
{
    static const step_t sc[] = { { R_BUSY, 0 }, { R_BUSY, 0 }, { R_OK, 0 }, { R_OK, 0 }, { R_OK, 0 } };
    static const step_t sc2[] = { { R_BUSY, 0 }, { R_BUSY, 0 }, { R_BUSY, 0 }, { R_OK, 0 }, { R_OK, 0 } };
    fake_t f = fake(sc, 5, 1);
    cg_client_t c;
    cg_client_summary_t s;
    cg_client_params_t p = params(&f);
    cg_client_io_t io = io_for(&f);
    memset(&s, 0, sizeof(s));
    p.retry_pause_ns = 0;
    p.busy_limit = cg_limit_unlimited();
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_COMPLETE);
    CHECK_EQ_U64(s.busy_replies, 2);
    CHECK_EQ_U64(s.retry_attempts, 2);
    CHECK_EQ_U64(s.batch_attempts, 3);
    CHECK_EQ_U64(f.sleeps_total, 0);                 /* no sleep for a zero pause */
    f = fake(sc2, 5, 1);
    io = io_for(&f);
    p = params(&f);
    p.retry_pause_ns = 0;
    p.busy_limit = cg_limit_unlimited();
    p.retries = 2;
    memset(&s, 0, sizeof(s));
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_INCOMPLETE);
    CHECK_EQ_U64(s.busy_replies, 3);
    CHECK_EQ_U64(s.retry_attempts, 2);
    CHECK_EQ_U64(s.dropped_batches, 1);
}

/* BUSY backoff: the pause doubles after every BUSY reply of the batch up to its cap, and starts
 * again from the base pause for the next batch; without a cap the pause is fixed */
static void test_busy_backoff(void)
{
    static const step_t sc[] = { { R_BUSY, 0 }, { R_BUSY, 0 }, { R_BUSY, 0 }, { R_BUSY, 0 }, { R_BUSY, 0 }, { R_OK, 0 },
                                 { R_BUSY, 0 }, { R_OK, 0 }, { R_OK, 0 }, { R_OK, 0 } };
    for (int capped = 0; capped < 2; ++capped) {
        fake_t f = fake(sc, 10, 2);
        cg_client_t c;
        cg_client_summary_t s;
        cg_client_params_t p = params(&f);
        cg_client_io_t io = io_for(&f);
        memset(&s, 0, sizeof(s));
        f.batch_gap_ns = 0;                       /* both batches due at once: every sleep is a BUSY pause */
        p.retry_pause_max_ns = capped ? 8 * MS : 0;
        CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_COMPLETE);
        CHECK_EQ_U64(s.busy_replies, 6);
        CHECK_EQ_U64(s.retry_attempts, 6);
        CHECK_EQ_U64(s.dropped_batches, 0);
        /* capped: 1 + 2 + 4 + 8 + 8 ms for the first batch, 1 ms for the second; fixed: 6 x 1 ms */
        CHECK_EQ_U64(f.sleeps_total, capped ? 24 * MS : 6 * MS);
    }
}

/* the run deadline equals the next send time: the sleep is not started (T24) */
static void test_exact_deadline(void)
{
    static const step_t sc[] = { { R_OK, 0 }, { R_OK, 0 } };
    fake_t f = fake(sc, 2, 3);
    cg_client_t c;
    cg_client_summary_t s;
    cg_client_params_t p = params(&f);
    cg_client_io_t io = io_for(&f);
    memset(&s, 0, sizeof(s));
    p.run_deadline_ns = f.clock + 10 * MS;           /* batch 2 is due exactly then */
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_DEADLINE);
    CHECK_EQ_U64(s.batches, 1);
    CHECK_EQ_U64(s.deadline_exceeded, 1);
    CHECK_EQ_U64(f.clock, 10 * S);                   /* never slept towards it */
    CHECK_EQ_U64(s.skipped_operations, 2);
}

/* clock: a failed read, and a clock that goes backwards, are both clock errors */
static void test_clock_failures(void)
{
    static const step_t sc[] = { { R_OK, 0 }, { R_OK, 0 }, { R_OK, 0 }, { R_OK, 0 } };
    for (int back = 0; back < 2; ++back) {
        fake_t f = fake(sc, 4, 2);
        cg_client_t c;
        cg_client_summary_t s;
        cg_client_params_t p = params(&f);
        cg_client_io_t io = io_for(&f);
        memset(&s, 0, sizeof(s));
        if (back) f.clock_back_at = 4; else f.clock_fail_at = 4;
        CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_CLOCK_ERROR);
        CHECK_EQ_U64(s.clock_errors, 1);
        CHECK_EQ_U64(c.state, CG_CS_ABORT);
    }
}

/* FLUSH refused: failed, STATS still asked; FLUSH timed out: failed, STATS skipped */
static void test_control_failed_vs_skipped(void)
{
    static const step_t refused[] = { { R_OK, 0 }, { R_REFUSE, 0 }, { R_OK, 0 } };
    static const step_t timeout[] = { { R_OK, 0 }, { R_REPLY_TMO, 0 }, { R_OK, 0 } };
    fake_t f = fake(refused, 3, 1);
    cg_client_t c;
    cg_client_summary_t s;
    cg_client_params_t p = params(&f);
    cg_client_io_t io = io_for(&f);
    memset(&s, 0, sizeof(s));
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_INCOMPLETE);
    CHECK_EQ_U64(s.failed_operations, 1);
    CHECK_EQ_U64(s.skipped_operations, 0);
    CHECK_EQ_U64(s.stats_ok, 1);
    CHECK_EQ_U64(s.flush_ok, 0);
    f = fake(timeout, 3, 1);
    io = io_for(&f);
    p = params(&f);
    memset(&s, 0, sizeof(s));
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_UNKNOWN_OUTCOME);
    CHECK_EQ_U64(s.failed_operations, 1);
    CHECK_EQ_U64(s.skipped_operations, 1);
    CHECK_EQ_U64(s.stats_ok, 0);
}

/* connect: NOT_FOUND is retried with a pause; after the last attempt the run fails */
static void test_connect(void)
{
    static const step_t sc[] = { { R_OK, 0 }, { R_OK, 0 }, { R_OK, 0 } };
    fake_t f = fake(sc, 3, 1);
    cg_client_t c;
    cg_client_summary_t s;
    cg_client_params_t p = params(&f);
    cg_client_io_t io = io_for(&f);
    memset(&s, 0, sizeof(s));
    f.connect_not_found = 2;
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_COMPLETE);
    CHECK_EQ_U64(f.sleeps_total, 200 * MS);
    f = fake(sc, 3, 1);
    io = io_for(&f);
    p = params(&f);
    memset(&s, 0, sizeof(s));
    f.connect_not_found = 3;
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_CONNECT_FAILED);
    CHECK_EQ_U64(s.connected, 0);
}

/* a protocol violation (wrong attempt echoed) and a stop request */
static void test_protocol_and_stop(void)
{
    static const step_t bad[] = { { R_BAD, 0 } };
    static const step_t ok[] = { { R_OK, 0 }, { R_OK, 0 }, { R_OK, 0 }, { R_OK, 0 } };
    fake_t f = fake(bad, 1, 2);
    cg_client_t c;
    cg_client_summary_t s;
    cg_client_params_t p = params(&f);
    cg_client_io_t io = io_for(&f);
    memset(&s, 0, sizeof(s));
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_PROTOCOL_ERROR);
    CHECK_EQ_U64(s.protocol_errors, 1);
    f = fake(ok, 4, 3);
    io = io_for(&f);
    p = params(&f);
    memset(&s, 0, sizeof(s));
    f.stop_after_batches = 1;
    CHECK_EQ_U64(cg_client_run(&c, &s, &p, &io), CG_OUT_INTERRUPTED);
    CHECK_EQ_U64(s.interrupted, 1);
    CHECK_EQ_U64(s.batch_attempts, 0);               /* the stop came before the first send */
    CHECK_EQ_U64(s.skipped_operations, 2);
}

/* two adapters with the same history take the same decisions (host and target share the automaton) */
static void test_same_history_same_decisions(void)
{
    static const step_t sc[] = { { R_BUSY, 3 * MS }, { R_OK, MS }, { R_BUSY, MS }, { R_BUSY, MS }, { R_OK, MS },
                                 { R_OK, MS }, { R_OK, MS } };
    fake_t a = fake(sc, 7, 3), b = fake(sc, 7, 3);
    cg_client_t ca, cb;
    cg_client_summary_t sa, sb;
    cg_client_params_t pa = params(&a), pb = params(&b);
    cg_client_io_t ia = io_for(&a), ib = io_for(&b);
    memset(&sa, 0, sizeof(sa));
    memset(&sb, 0, sizeof(sb));
    ib.on_attempt = NULL;                            /* a different adapter: no attempt log */
    CHECK_EQ_U64(cg_client_run(&ca, &sa, &pa, &ia), cg_client_run(&cb, &sb, &pb, &ib));
    CHECK_EQ_U64(ca.trace_len, cb.trace_len);
    CHECK(memcmp(ca.trace, cb.trace, sizeof(ca.trace)) == 0);
    CHECK_EQ_U64(sa.busy_replies, sb.busy_replies);
    CHECK_EQ_U64(sa.retry_attempts, 3);
    CHECK_EQ_U64(a.clock, b.clock);
}

int main(void)
{
    RUN(test_complete);
    RUN(test_first_send_timeout);
    RUN(test_busy_budget_zero);
    RUN(test_zero_pause_and_retries);
    RUN(test_busy_backoff);
    RUN(test_exact_deadline);
    RUN(test_clock_failures);
    RUN(test_control_failed_vs_skipped);
    RUN(test_connect);
    RUN(test_protocol_and_stop);
    RUN(test_same_history_same_decisions);
    TEST_MAIN_END("test_client_fsm");
}
