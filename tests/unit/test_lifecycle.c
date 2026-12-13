/* V3.3 B2: one lifecycle rule for member samples (N32-01), loss ledger, reference lateness
 * contract, evidence and verdict of a window.
 *
 * The N32-01 checks use only the V3.2 API (status, matched, skew), so this file also builds against
 * V3.2/master without the evidence fields; there test_n32_01 fails (SKEW_EXCEEDED instead of OK in
 * the next-batch and drop_oldest cases) - that is the regression it pins. */
#include "cg_test.h"
#include "cg_test_util.h"

#include "cg_alignment.h"

#ifdef CG_EVF_LOSS
#define HAVE_EVIDENCE 1
#else
#define HAVE_EVIDENCE 0
#endif

static cg_core_t g_core;
static collector_t g_col;
static cg_window_record_t g_win[256];
static uint32_t g_nwin;

static void wsink(void *ctx, const cg_window_record_t *w)
{
    (void)ctx;
    if (g_nwin < 256u) g_win[g_nwin] = *w;
    g_nwin++;
}

static const char *const k_cfg =
    "[monitor]\nconfig_schema = 1\ntick = 50ms\noverflow_policy = %s\n[domain 1]\nkind = monotonic\n"
    "[source 1]\nname = IMU\ndomain = 1\nreorder_window = 64\nmax_lateness = 15ms\nrate_hz = 40\nretention = %s\nsilence_timeout = 0\n"
    "[source 2]\nname = RADAR\ndomain = 1\nreorder_window = 64\nmax_lateness = 20ms\nrate_hz = 50\nsilence_timeout = 0\n"
    "[source 3]\nname = GPS\ndomain = 1\nreorder_window = 64\nmax_lateness = %s\nsilence_timeout = 0\n"
    "[group 1]\nreference = 3\nmembers = 1@5ms, 2@30ms\nmax_skew = %s\ntimeout = 300ms\n";

static const char *const k_policies[3] = { "backpressure", "strict_backpressure", "drop_oldest" };

static void start(const char *policy, const char *ref_lateness, const char *max_skew, const char *retention)
{
    cg_config_t cfg;
    char text[2048];
    (void)snprintf(text, sizeof(text), k_cfg, policy, retention, ref_lateness, max_skew);
    CHECK(load_config_or_die(text, &cfg) == 0);
    collector_reset(&g_col);
    g_nwin = 0;
    CHECK(cg_core_init(&g_core, &cfg, collector_sink, &g_col) == 0);
    cg_core_set_window_sink(&g_core, wsink, NULL);
    cg_core_begin_session(&g_core, 1, T0);
}

static cg_frame_wire_t fr(uint32_t src, uint64_t seq, uint64_t t)
{
    return mkframe(src, 1, 1, seq, t);
}

static uint32_t ingest(const cg_frame_wire_t *f, uint32_t n, uint64_t arrival)
{
    cg_ingest_result_t r;
    cg_core_ingest(&g_core, f, n, arrival, 1, &r);
    return r.status;
}

static const cg_window_record_t *win_at(uint64_t ref)
{
    const cg_window_record_t *w = NULL;
    for (uint32_t i = 0; i < g_nwin && i < 256u; ++i) {
        if (g_win[i].ref_ns == ref) w = &g_win[i];
    }
    return w;
}

static void flush(uint64_t now)
{
    cg_flush_result_t f;
    cg_core_flush(&g_core, now, &f);
}

#if HAVE_EVIDENCE
static void check_outcome(const cg_window_record_t *w, uint32_t evidence, uint32_t verdict, uint32_t flags)
{
    CHECK(w != NULL);
    if (w == NULL) return;
    CHECK_EQ_U64(w->evidence, evidence);
    CHECK_EQ_U64(w->verdict, verdict);
    CHECK_EQ_U64(w->evidence_flags, flags);
    CHECK_EQ_U64(w->pressure, (flags & (CG_EVF_LOSS | CG_EVF_CONTRACT)) != 0u);
}
#endif

/* ---------------- N32-01 ---------------- */

/* Window A at T0 closes READY. IMU and RADAR at T0+4 ms then arrive late for A but useful for a
 * future reference; GPS T0+4 ms arrives in the same batch (both orders) or in the next one.
 * max_skew = 3 ms: keeping the samples gives skew 0 (OK); dropping them selected T0 (4 ms, proven
 * SKEW_EXCEEDED with pressure 0) in V3.2. */
static void n32_case(const char *policy, int layout)
{
    cg_frame_wire_t b[3];
    const cg_window_record_t *w;
    start(policy, "0", "3ms", "5s");
    b[0] = fr(3, 0, T0); b[1] = fr(1, 0, T0); b[2] = fr(2, 0, T0);
    CHECK_EQ_U64(ingest(b, 3, T0 + 1 * MS), CG_STATUS_OK);
    b[0] = fr(1, 1, T0 + 40 * MS); b[1] = fr(2, 1, T0 + 60 * MS);
    CHECK_EQ_U64(ingest(b, 2, T0 + 61 * MS), CG_STATUS_OK);
    CHECK_EQ_U64(g_nwin, 1);                                       /* A closed READY */
    switch (layout) {
    case 0: /* same batch, members first */
        b[0] = fr(1, 2, T0 + 4 * MS); b[1] = fr(2, 2, T0 + 4 * MS); b[2] = fr(3, 1, T0 + 4 * MS);
        CHECK_EQ_U64(ingest(b, 3, T0 + 62 * MS), CG_STATUS_OK);
        break;
    case 1: /* same batch, reference first */
        b[0] = fr(3, 1, T0 + 4 * MS); b[1] = fr(1, 2, T0 + 4 * MS); b[2] = fr(2, 2, T0 + 4 * MS);
        CHECK_EQ_U64(ingest(b, 3, T0 + 62 * MS), CG_STATUS_OK);
        break;
    case 2: /* members, then the reference in the next batch (the V3.2 failure) */
        b[0] = fr(1, 2, T0 + 4 * MS); b[1] = fr(2, 2, T0 + 4 * MS);
        CHECK_EQ_U64(ingest(b, 2, T0 + 62 * MS), CG_STATUS_OK);
        b[0] = fr(3, 1, T0 + 4 * MS);
        CHECK_EQ_U64(ingest(b, 1, T0 + 63 * MS), CG_STATUS_OK);
        break;
    default: /* members, then the reference two batches later */
        b[0] = fr(1, 2, T0 + 4 * MS); b[1] = fr(2, 2, T0 + 4 * MS);
        CHECK_EQ_U64(ingest(b, 2, T0 + 62 * MS), CG_STATUS_OK);
        b[0] = fr(1, 3, T0 + 41 * MS);
        CHECK_EQ_U64(ingest(b, 1, T0 + 63 * MS), CG_STATUS_OK);
        b[0] = fr(3, 1, T0 + 4 * MS);
        CHECK_EQ_U64(ingest(b, 1, T0 + 64 * MS), CG_STATUS_OK);
        break;
    }
    flush(T0 + 400 * MS);
    w = win_at(T0 + 4 * MS);
    CHECK(w != NULL);
    if (w == NULL) return;
    if (w->status != CG_WSTATUS_OK || w->skew_ns != 0u)
        fprintf(stderr, "  N32-01 policy=%s layout=%d: status=%s matched=%u skew=%llu\n", policy, layout,
                cg_window_status_name(w->status), w->matched, (unsigned long long)w->skew_ns);
    CHECK_EQ_U64(w->matched, 2);
    CHECK_EQ_U64(w->skew_ns, 0);
    CHECK_EQ_U64(w->status, CG_WSTATUS_OK);
    CHECK_EQ_U64(w->pressure, 0);
#if HAVE_EVIDENCE
    check_outcome(w, CG_EVIDENCE_COMPLETE, CG_VERDICT_PASS, 0u);
#endif
    CHECK_EQ_U64(collector_find(&g_col, CG_EV_LATE_SAMPLE, 1, 0) != NULL, 1); /* still reported late */
}

static void test_n32_01(void)
{
    for (int p = 0; p < 3; ++p) {
        for (int layout = 0; layout < 4; ++layout) n32_case(k_policies[p], layout);
    }
}

/* Finality is not N32-01: when the reference comes first, the window at T0+4 closes READY at once -
 * both member watermarks have passed it - and the IMU/RADAR samples at T0+4 that arrive afterwards
 * break their own sources' lateness contract. The closed window is not changed; the late arrival is
 * reported (LATE_SAMPLE) and the window keeps what it had when it closed. */
static void test_finality_after_ready(void)
{
    cg_frame_wire_t b[3];
    const cg_window_record_t *w;
    start("backpressure", "0", "3ms", "5s");
    b[0] = fr(3, 0, T0); b[1] = fr(1, 0, T0); b[2] = fr(2, 0, T0);
    ingest(b, 3, T0 + 1 * MS);
    b[0] = fr(1, 1, T0 + 40 * MS); b[1] = fr(2, 1, T0 + 60 * MS);
    ingest(b, 2, T0 + 61 * MS);
    b[0] = fr(3, 1, T0 + 4 * MS);
    ingest(b, 1, T0 + 62 * MS);
    CHECK_EQ_U64(g_nwin, 2);                       /* closed READY within that batch */
    b[0] = fr(1, 2, T0 + 4 * MS); b[1] = fr(2, 2, T0 + 4 * MS);
    ingest(b, 2, T0 + 63 * MS);
    flush(T0 + 400 * MS);
    w = win_at(T0 + 4 * MS);
    CHECK(w != NULL);
    if (w == NULL) return;
    CHECK_EQ_U64(w->close_reason, CG_CLOSE_READY);
    CHECK_EQ_U64(w->skew_ns, 4 * MS);
    CHECK_EQ_U64(w->status, CG_WSTATUS_SKEW_EXCEEDED);
    CHECK(collector_find(&g_col, CG_EV_LATE_SAMPLE, 1, 0) != NULL);
}

/* A late sample useful to two future, overlapping windows serves both. */
static void test_overlapping_windows(void)
{
    cg_frame_wire_t b[3];
    const cg_window_record_t *w1, *w2;
    start("backpressure", "0", "3ms", "5s");
    b[0] = fr(3, 0, T0); b[1] = fr(1, 0, T0); b[2] = fr(2, 0, T0);
    ingest(b, 3, T0 + 1 * MS);
    b[0] = fr(1, 1, T0 + 40 * MS); b[1] = fr(2, 1, T0 + 60 * MS);
    ingest(b, 2, T0 + 61 * MS);
    b[0] = fr(1, 2, T0 + 4 * MS); b[1] = fr(2, 2, T0 + 4 * MS);
    ingest(b, 2, T0 + 62 * MS);
    b[0] = fr(3, 1, T0 + 2 * MS);
    ingest(b, 1, T0 + 63 * MS);
    b[0] = fr(3, 2, T0 + 7 * MS);
    ingest(b, 1, T0 + 64 * MS);
    flush(T0 + 400 * MS);
    w1 = win_at(T0 + 2 * MS);
    w2 = win_at(T0 + 7 * MS);
    CHECK(w1 != NULL && w2 != NULL);
    if (w1 == NULL || w2 == NULL) return;
    CHECK_EQ_U64(w1->skew_ns, 2 * MS);  /* IMU T0+4 and RADAR T0+4 vs ref T0+2 */
    CHECK_EQ_U64(w2->skew_ns, 3 * MS);  /* the same samples vs ref T0+7 */
    CHECK_EQ_U64(w1->status, CG_WSTATUS_OK);
    CHECK_EQ_U64(w2->status, CG_WSTATUS_OK);
}

#if HAVE_EVIDENCE

/* ---------------- usefulness rule ---------------- */

static void test_usefulness_boundaries(void)
{
    cg_frame_wire_t b[3];
    const cg_align_group_t *g;
    start("backpressure", "10ms", "20ms", "5s");
    g = &g_core.groups[0];
    /* nothing closed, no reference yet: everything is useful */
    CHECK_EQ_U64(cg_align_usefulness(g, 0, T0), CG_USE_USEFUL);
    b[0] = fr(3, 0, T0 + 100 * MS); b[1] = fr(1, 0, T0 + 100 * MS); b[2] = fr(2, 0, T0 + 100 * MS);
    ingest(b, 3, T0 + 101 * MS);
    /* W_ref = 100 - 10 = 90 ms; IMU tolerance 5 ms. Open window at 100 needs [95, 105]. */
    CHECK_EQ_U64(cg_align_usefulness(g, 0, T0 + 85 * MS), CG_USE_USEFUL);            /* 85 + 5 == W_ref */
    CHECK_EQ_U64(cg_align_usefulness(g, 0, T0 + 85 * MS - 1), CG_USE_CONTRACT_EXCLUDED);
    CHECK_EQ_U64(cg_align_usefulness(g, 0, T0 + 95 * MS), CG_USE_USEFUL);            /* needed by the open window */
    b[0] = fr(1, 1, T0 + 140 * MS); b[1] = fr(2, 1, T0 + 160 * MS);
    ingest(b, 2, T0 + 161 * MS);                                                    /* window 100 closes: c = 100 */
    CHECK_EQ_U64(g->has_closed, 1);
    CHECK_EQ_U64(cg_align_usefulness(g, 0, T0 + 95 * MS), CG_USE_EXCLUDED);           /* 95 + 5 == c */
    CHECK_EQ_U64(cg_align_usefulness(g, 0, T0 + 95 * MS + 1), CG_USE_USEFUL);
    CHECK_EQ_U64(cg_align_usefulness(g, 1, T0 + 70 * MS), CG_USE_EXCLUDED);           /* RADAR tol 30 */
    CHECK_EQ_U64(cg_align_usefulness(g, 1, T0 + 70 * MS + 1), CG_USE_USEFUL);
    /* admission predicates agree with commit */
    CHECK_EQ_U64(cg_align_would_store(g, 0, T0 + 95 * MS, NULL, 0), 0);
    CHECK_EQ_U64(cg_align_would_store(g, 0, T0 + 96 * MS, NULL, 0), 1);
    CHECK_EQ_U64(cg_align_opens_window(g, T0 + 100 * MS), 0);                        /* <= c */
    CHECK_EQ_U64(cg_align_opens_window(g, T0 + 100 * MS + 1), 1);
}

/* ---------------- loss ledger and evidence ---------------- */

/* 256 IMU samples every 5 ms fill the buffer; one more under drop_oldest evicts IMU@T0 (OVERFLOW).
 * Window at T0+2: the kept IMU T0+5 is 3 ms away, the lost T0 only 2 ms: the loss is significant,
 * the measurement OK, the verdict INDETERMINATE. Window at T0+600 ms: complete, PASS. */
static void test_overflow_loss_is_significant_only_nearby(void)
{
    cg_frame_wire_t b[32];
    uint64_t seq = 0;
    const cg_window_record_t *w;
    start("drop_oldest", "0", "20ms", "5s");
    while (seq < 257u) {
        uint32_t k = 0;
        for (; k < 32u && seq < 257u; ++k, ++seq) b[k] = fr(1, seq, T0 + seq * 5 * MS);
        ingest(b, k, T0 + 1300 * MS);
    }
    CHECK_EQ_U64(g_core.groups[0].members[0].count, CG_SOURCE_BUFFER_CAPACITY);
    CHECK_EQ_U64(g_core.groups[0].samples_lost[CG_LOSS_OVERFLOW], 1);
    CHECK_EQ_U64(g_core.groups[0].members[0].ledger_count, 1);
    b[0] = fr(3, 0, T0 + 2 * MS); b[1] = fr(2, 0, T0 + 2 * MS);
    b[2] = fr(3, 1, T0 + 600 * MS); b[3] = fr(2, 1, T0 + 600 * MS);
    CHECK_EQ_U64(ingest(b, 4, T0 + 1301 * MS), CG_STATUS_OK);
    flush(T0 + 1400 * MS);
    w = win_at(T0 + 2 * MS);
    CHECK(w != NULL);
    if (w != NULL) {
        CHECK_EQ_U64(w->status, CG_WSTATUS_OK);
        CHECK_EQ_U64(w->skew_ns, 3 * MS);
        check_outcome(w, CG_EVIDENCE_PARTIAL, CG_VERDICT_INDETERMINATE, CG_EVF_LOSS);
    }
    check_outcome(win_at(T0 + 600 * MS), CG_EVIDENCE_COMPLETE, CG_VERDICT_PASS, 0u);
    CHECK_EQ_U64(g_core.groups[0].by_verdict[CG_VERDICT_PASS], 1);
    CHECK_EQ_U64(g_core.groups[0].by_evidence[CG_EVIDENCE_PARTIAL], 1);
}

/* 40 overflow losses into a 32-entry ledger: exact counter, bounded ledger, merged entries make the
 * nearby window conservatively PARTIAL with the MERGED flag. */
static void test_ledger_merge(void)
{
    cg_frame_wire_t b[32];
    uint64_t seq = 0;
    uint64_t covered = 0;
    const cg_align_member_t *m;
    const cg_window_record_t *w;
    start("drop_oldest", "0", "20ms", "5s");
    while (seq < 296u) {
        uint32_t k = 0;
        for (; k < 32u && seq < 296u; ++k, ++seq) b[k] = fr(1, seq, T0 + seq * 5 * MS);
        ingest(b, k, T0 + 1500 * MS);
    }
    m = &g_core.groups[0].members[0];
    CHECK_EQ_U64(g_core.groups[0].samples_lost[CG_LOSS_OVERFLOW], 40);
    CHECK_EQ_U64(m->ledger_count, CG_LOSS_LEDGER);
    CHECK_EQ_U64(g_core.groups[0].ledger_merges, 40u - CG_LOSS_LEDGER);
    for (uint32_t i = 0; i < m->ledger_count; ++i) {
        covered += m->ledger[i].count;
        CHECK(m->ledger[i].t_lo <= m->ledger[i].t_hi);
        CHECK(m->ledger[i].t_lo >= T0 && m->ledger[i].t_hi <= T0 + 195 * MS);
    }
    CHECK_EQ_U64(covered, 40);                     /* every loss is inside some interval */
    b[0] = fr(3, 0, T0 + 2 * MS); b[1] = fr(2, 0, T0 + 2 * MS);
    ingest(b, 2, T0 + 1501 * MS);
    flush(T0 + 1600 * MS);
    w = win_at(T0 + 2 * MS);
    CHECK(w != NULL);
    if (w != NULL) {
        CHECK_EQ_U64(w->status, CG_WSTATUS_INCOMPLETE);   /* IMU T0..T0+195 ms are gone */
        CHECK(w->evidence_flags & CG_EVF_LOSS);
        CHECK(w->evidence_flags & CG_EVF_MERGED);
        CHECK_EQ_U64(w->evidence, CG_EVIDENCE_PARTIAL);
    }
}

/* Retention removes a still useful sample: recorded as RETENTION, the window that could have used it
 * is PARTIAL. */
static void test_retention_loss(void)
{
    cg_frame_wire_t b[3];
    const cg_window_record_t *w;
    start("backpressure", "0", "20ms", "100ms");
    b[0] = fr(1, 0, T0); b[1] = fr(1, 1, T0 + 200 * MS);
    ingest(b, 2, T0 + 201 * MS);                    /* T0 is beyond retention once 200 is in */
    CHECK_EQ_U64(g_core.groups[0].samples_lost[CG_LOSS_RETENTION], 1);
    b[0] = fr(3, 0, T0 + 1 * MS); b[1] = fr(2, 0, T0 + 1 * MS);
    ingest(b, 2, T0 + 202 * MS);
    flush(T0 + 600 * MS);
    w = win_at(T0 + 1 * MS);
    CHECK(w != NULL);
    if (w != NULL) {
        CHECK_EQ_U64(w->status, CG_WSTATUS_INCOMPLETE);
        CHECK(w->evidence_flags & CG_EVF_LOSS);
        CHECK_EQ_U64(w->verdict, CG_VERDICT_INDETERMINATE);
    }
}

/* ---------------- reference lateness contract ---------------- */

/* With room, contract-excluded samples stay: a late reference still finds its sample (COMPLETE).
 * Under strict backpressure with a full buffer they are the first to give up their slot (CONTRACT
 * loss, no BUSY), and only a contract-breaking reference sees the loss. */
static void test_late_reference_contract(void)
{
    cg_frame_wire_t b[32];
    uint64_t seq = 0;
    const cg_window_record_t *w;

    start("backpressure", "0", "20ms", "5s");
    for (; seq < 20u; ++seq) b[seq] = fr(1, seq, T0 + seq * 10 * MS);
    ingest(b, 20, T0 + 200 * MS);
    b[0] = fr(3, 0, T0 + 150 * MS); b[1] = fr(2, 0, T0 + 150 * MS);
    ingest(b, 2, T0 + 201 * MS);
    CHECK_EQ_U64(cg_align_usefulness(&g_core.groups[0], 0, T0 + 20 * MS), CG_USE_CONTRACT_EXCLUDED);
    b[0] = fr(3, 1, T0 + 20 * MS); b[1] = fr(2, 1, T0 + 20 * MS);   /* below W_ref = 150 */
    ingest(b, 2, T0 + 202 * MS);
    CHECK_EQ_U64(g_core.groups[0].ref_contract_violations, 1);
    flush(T0 + 400 * MS);
    w = win_at(T0 + 20 * MS);
    CHECK(w != NULL);
    if (w != NULL) {
        CHECK_EQ_U64(w->matched, 2);
        CHECK_EQ_U64(w->skew_ns, 0);
        check_outcome(w, CG_EVIDENCE_COMPLETE, CG_VERDICT_PASS, 0u);
    }

    start("strict_backpressure", "0", "20ms", "5s");
    seq = 0;
    while (seq < 256u) {
        for (uint32_t k = 0; k < 32u; ++k, ++seq) b[k] = fr(1, seq, T0 + seq * 5 * MS);
        CHECK_EQ_U64(ingest(b, 32, T0 + 1300 * MS), CG_STATUS_OK);
    }
    b[0] = fr(3, 0, T0 + 1270 * MS); b[1] = fr(2, 0, T0 + 1270 * MS);
    CHECK_EQ_U64(ingest(b, 2, T0 + 1301 * MS), CG_STATUS_OK);       /* W_ref = 1270 ms */
    for (uint32_t k = 0; k < 10u; ++k, ++seq) b[k] = fr(1, seq, T0 + seq * 5 * MS);
    CHECK_EQ_U64(ingest(b, 10, T0 + 1330 * MS), CG_STATUS_OK);      /* V3.2: BUSY (nothing reclaimable) */
    CHECK_EQ_U64(g_core.groups[0].samples_lost[CG_LOSS_CONTRACT], 10);
    CHECK_EQ_U64(g_core.groups[0].members[0].count, CG_SOURCE_BUFFER_CAPACITY);
    b[0] = fr(3, 1, T0 + 2 * MS); b[1] = fr(2, 1, T0 + 2 * MS);    /* breaks the contract */
    CHECK_EQ_U64(ingest(b, 2, T0 + 1331 * MS), CG_STATUS_OK);
    flush(T0 + 1500 * MS);
    w = win_at(T0 + 2 * MS);
    CHECK(w != NULL);
    if (w != NULL) {
        CHECK(w->evidence_flags & CG_EVF_CONTRACT);
        CHECK_EQ_U64(w->evidence, CG_EVIDENCE_PARTIAL);
        CHECK_EQ_U64(w->pressure, 1);
    }
    w = win_at(T0 + 1270 * MS);                                     /* on time: CONTRACT entries do not apply */
    CHECK(w != NULL);
    if (w != NULL) CHECK_EQ_U64(w->evidence_flags & CG_EVF_CONTRACT, 0);
}

/* ---------------- admission ---------------- */

/* strict_backpressure, buffer full of useful samples and no reference: BUSY, nothing changes. */
static void test_busy_without_partial_acceptance(void)
{
    cg_frame_wire_t b[32];
    uint64_t seq = 0;
    uint64_t accepted;
    start("strict_backpressure", "0", "20ms", "5s");
    while (seq < 256u) {
        for (uint32_t k = 0; k < 32u; ++k, ++seq) b[k] = fr(1, seq, T0 + seq * 5 * MS);
        ingest(b, 32, T0 + 1300 * MS);
    }
    accepted = g_core.stats.frames_accepted;
    b[0] = fr(2, 0, T0 + 10 * MS); b[1] = fr(1, seq, T0 + seq * 5 * MS);
    CHECK_EQ_U64(ingest(b, 2, T0 + 1400 * MS), CG_STATUS_BUSY);
    CHECK_EQ_U64(g_core.stats.frames_accepted, accepted);              /* the RADAR frame is not taken either */
    CHECK_EQ_U64(g_core.groups[0].members[0].count, CG_SOURCE_BUFFER_CAPACITY);
    CHECK_EQ_U64(g_core.groups[0].members[1].count, 0);
    CHECK_EQ_U64(g_core.groups[0].members[0].ledger_count, 0);
    for (uint32_t r = 0; r < (uint32_t)CG_LOSS_REASON_COUNT; ++r) CHECK_EQ_U64(g_core.groups[0].samples_lost[r], 0);
}

/* A late reference opens no window and reserves nothing: with the pending table full, it does not
 * make the batch BUSY (V3.2 counted it as a window to open). */
static void test_late_reference_reserves_nothing(void)
{
    cg_frame_wire_t b[32];
    start("strict_backpressure", "0", "20ms", "5s");
    b[0] = fr(3, 0, T0); b[1] = fr(1, 0, T0); b[2] = fr(2, 0, T0);
    ingest(b, 3, T0 + 1 * MS);
    b[0] = fr(1, 1, T0 + 40 * MS); b[1] = fr(2, 1, T0 + 60 * MS);
    ingest(b, 2, T0 + 61 * MS);
    CHECK_EQ_U64(g_nwin, 1);
    for (uint32_t k = 0; k < CG_MAX_PENDING_WINDOWS; ++k) b[k] = fr(3, 1u + k, T0 + (100u + 10u * k) * MS);
    CHECK_EQ_U64(ingest(b, CG_MAX_PENDING_WINDOWS, T0 + 450 * MS), CG_STATUS_OK);
    CHECK_EQ_U64(cg_align_pending_free(&g_core.groups[0]), 0);
    b[0] = fr(3, 1u + CG_MAX_PENDING_WINDOWS, T0);                 /* <= last closed reference */
    CHECK_EQ_U64(ingest(b, 1, T0 + 451 * MS), CG_STATUS_OK);
    CHECK(collector_find(&g_col, CG_EV_LATE_SAMPLE, 3, 0) != NULL);
}

/* ---------------- duplicate, restart, deadline, early close ---------------- */

static void test_duplicate_not_stored(void)
{
    cg_frame_wire_t b[2];
    start("backpressure", "0", "20ms", "5s");
    b[0] = fr(1, 0, T0); b[1] = fr(1, 0, T0);
    ingest(b, 2, T0 + 1 * MS);
    CHECK_EQ_U64(g_core.groups[0].members[0].count, 1);
    CHECK_EQ_U64(g_core.groups[0].members[0].ledger_count, 0);
}

static void test_restart_resets_lifecycle(void)
{
    cg_frame_wire_t b[32];
    uint64_t seq = 0;
    const cg_align_group_t *g = &g_core.groups[0];
    start("drop_oldest", "0", "20ms", "5s");
    while (seq < 260u) {
        uint32_t k = 0;
        for (; k < 32u && seq < 260u; ++k, ++seq) b[k] = fr(1, seq, T0 + seq * 5 * MS);
        ingest(b, k, T0 + 1300 * MS);
    }
    b[0] = fr(3, 0, T0 + 1200 * MS);
    ingest(b, 1, T0 + 1301 * MS);
    CHECK(g->members[0].ledger_count > 0u);
    CHECK_EQ_U64(g->ref_has_latest, 1);
    /* IMU restarts: its samples and ledger go, every open window is ABORTED with UNKNOWN evidence */
    b[0] = mkframe(1, 1, 2, 0, T0 + 1310 * MS);
    ingest(b, 1, T0 + 1311 * MS);
    CHECK_EQ_U64(g->members[0].ledger_count, 0);
    CHECK_EQ_U64(g->members[0].count, 1);
    CHECK(win_at(T0 + 1200 * MS) != NULL);
    if (win_at(T0 + 1200 * MS) != NULL) {
        CHECK_EQ_U64(win_at(T0 + 1200 * MS)->status, CG_WSTATUS_ABORTED);
        CHECK_EQ_U64(win_at(T0 + 1200 * MS)->evidence, CG_EVIDENCE_UNKNOWN);
        CHECK_EQ_U64(win_at(T0 + 1200 * MS)->verdict, CG_VERDICT_INDETERMINATE);
    }
    /* GPS restarts: the bound of future references starts again */
    b[0] = mkframe(3, 1, 2, 0, T0 + 5 * MS);
    ingest(b, 1, T0 + 1312 * MS);
    CHECK_EQ_U64(g->has_closed, 0);
    CHECK_EQ_U64(g->ref_has_latest, 1);
    CHECK_EQ_U64(g->ref_latest_ns, T0 + 5 * MS);
    CHECK_EQ_U64(g->ref_contract_violations, 0);
    /* a new session clears everything */
    cg_core_begin_session(&g_core, 2, T0 + 2000 * MS);
    CHECK_EQ_U64(g->ref_has_latest, 0);
    CHECK_EQ_U64(g->members[0].ledger_count, 0);
}

/* The window deadline is exclusive: a member arriving exactly at created + timeout does not join;
 * the window ends TIMEOUT/INCOMPLETE with COMPLETE evidence (the deadline is the contract). */
static void test_exact_deadline(void)
{
    cg_frame_wire_t b[2];
    const cg_window_record_t *w;
    start("backpressure", "0", "20ms", "5s");
    b[0] = fr(3, 0, T0); b[1] = fr(1, 0, T0);
    ingest(b, 2, T0 + 10 * MS);
    b[0] = fr(2, 0, T0);
    ingest(b, 1, T0 + 310 * MS);
    w = win_at(T0);
    CHECK(w != NULL);
    if (w == NULL) return;
    CHECK_EQ_U64(w->close_reason, CG_CLOSE_TIMEOUT);
    CHECK_EQ_U64(w->matched, 1);
    check_outcome(w, CG_EVIDENCE_COMPLETE, CG_VERDICT_INDETERMINATE, 0u);
}

/* DISCONNECT before RADAR's watermark passed: the measurement may be OK, the evidence is not. */
static void test_early_close(void)
{
    cg_frame_wire_t b[3];
    for (int unclean = 0; unclean < 2; ++unclean) {
        const cg_window_record_t *w;
        start("backpressure", "0", "20ms", "5s");
        b[0] = fr(3, 0, T0); b[1] = fr(1, 0, T0); b[2] = fr(2, 0, T0);
        ingest(b, 3, T0 + 1 * MS);
        cg_core_end_session(&g_core, T0 + 2 * MS, unclean);
        w = win_at(T0);
        CHECK(w != NULL);
        if (w == NULL) continue;
        CHECK_EQ_U64(w->status, CG_WSTATUS_OK);
        if (unclean) check_outcome(w, CG_EVIDENCE_PARTIAL, CG_VERDICT_INDETERMINATE, CG_EVF_EARLY_CLOSE);
        else check_outcome(w, CG_EVIDENCE_COMPLETE, CG_VERDICT_PASS, 0u);
    }
}

/* the verdict table (docs/protocol.md) */
static void test_verdict_table(void)
{
    CHECK_EQ_U64(cg_window_verdict(CG_WSTATUS_OK, CG_EVIDENCE_COMPLETE), CG_VERDICT_PASS);
    CHECK_EQ_U64(cg_window_verdict(CG_WSTATUS_SKEW_EXCEEDED, CG_EVIDENCE_COMPLETE), CG_VERDICT_FAIL);
    for (uint32_t s = 0; s < (uint32_t)CG_WSTATUS_COUNT; ++s) {
        CHECK_EQ_U64(cg_window_verdict(s, CG_EVIDENCE_PARTIAL), CG_VERDICT_INDETERMINATE);
        CHECK_EQ_U64(cg_window_verdict(s, CG_EVIDENCE_UNKNOWN), CG_VERDICT_INDETERMINATE);
        if (s != CG_WSTATUS_OK && s != CG_WSTATUS_SKEW_EXCEEDED)
            CHECK_EQ_U64(cg_window_verdict(s, CG_EVIDENCE_COMPLETE), CG_VERDICT_INDETERMINATE);
    }
}
#endif /* HAVE_EVIDENCE */

/* B5: the counterexample the SMT bounded model (tests/tools/test_lifecycle_smt.py) finds for the
 * V3.2 drop rule, replayed on the Alignment API. One member (RADAR), tolerance 1, timeout 1, no
 * watermark ever passes. Window r=0 opens at 1000 and times out at 1001 (closed horizon 0 + 1 = 1).
 * The sample t=1 arrives at 1002: no window is open, so V3.2 dropped it silently (t <= horizon).
 * The reference r=1 opens at 1003 and times out at 1004: the sample is at distance 0. V3.2: matched 0,
 * no flag (a COMPLETE window that is wrong); here: matched 1 - the sample is not EXCLUDED
 * (t + tol = 2 > c = 0). Uses only the V3.2 API, so it also fails on master. */
static cg_window_record_t g_smt_rec[4];
static uint32_t g_smt_n;
static void smt_sink(void *ctx, const cg_window_record_t *w)
{
    (void)ctx;
    if (g_smt_n < 4u) g_smt_rec[g_smt_n] = *w;
    g_smt_n++;
}

static void test_smt_counterexample_v32(void)
{
    static cg_align_group_t grp;
    cg_emitter_t em;
    cg_sample_t s;
    memset(&grp, 0, sizeof(grp));
    memset(&em, 0, sizeof(em));
    em.wfn = smt_sink;
    em.session_id = 1;
    g_smt_n = 0;
    grp.group_id = 1; grp.reference_source = 3; grp.member_count = 2;
    grp.timeout_ns = 1; grp.max_skew_ns = 1000000; grp.next_window_id = 1;
    for (unsigned m = 0; m < 2u; ++m) {
        grp.members[m].source_id = m + 1u;
        grp.members[m].tolerance_ns = 1;
        grp.members[m].max_lateness_ns = 1000000000u;
        grp.members[m].retention_ns = UINT64_MAX;
    }
    memset(&s, 0, sizeof(s));
    cg_align_expire(&grp, 1000, &em);
    s.t_ns = 0; s.arrival_ns = 1000;
    cg_align_add_reference(&grp, &s, &em);
    (void)cg_align_poll(&grp, 1000, CG_ALIGN_POLL, &em);
    cg_align_expire(&grp, 1001, &em);                       /* window r=0 closes (TIMEOUT) */
    (void)cg_align_poll(&grp, 1001, CG_ALIGN_POLL, &em);
    CHECK_EQ_U64(g_smt_n, 1);
    cg_align_expire(&grp, 1002, &em);
    s.t_ns = 1; s.arrival_ns = 1002; s.sequence = 1;
    cg_align_add_member(&grp, 1, &s, 1002, &em);            /* RADAR t=1: late for r=0, needed by r=1 */
    (void)cg_align_poll(&grp, 1002, CG_ALIGN_POLL, &em);
    cg_align_expire(&grp, 1003, &em);
    s.t_ns = 1; s.arrival_ns = 1003; s.sequence = 2;
    cg_align_add_reference(&grp, &s, &em);
    (void)cg_align_poll(&grp, 1003, CG_ALIGN_POLL, &em);
    cg_align_expire(&grp, 1004, &em);                       /* window r=1 closes (TIMEOUT) */
    (void)cg_align_poll(&grp, 1004, CG_ALIGN_POLL, &em);
    CHECK_EQ_U64(g_smt_n, 2);
    CHECK_EQ_U64(g_smt_rec[1].ref_ns, 1);
    CHECK_EQ_U64(g_smt_rec[1].close_reason, CG_CLOSE_TIMEOUT);
    CHECK_EQ_U64(g_smt_rec[1].matched, 1);                  /* V3.2: 0 */
    CHECK_EQ_U64(g_smt_rec[1].status, CG_WSTATUS_INCOMPLETE); /* IMU has no sample in either run */
}

int main(void)
{
    RUN(test_n32_01);
    RUN(test_overlapping_windows);
    RUN(test_finality_after_ready);
    RUN(test_smt_counterexample_v32);
#if HAVE_EVIDENCE
    RUN(test_usefulness_boundaries);
    RUN(test_overflow_loss_is_significant_only_nearby);
    RUN(test_ledger_merge);
    RUN(test_retention_loss);
    RUN(test_late_reference_contract);
    RUN(test_busy_without_partial_acceptance);
    RUN(test_late_reference_reserves_nothing);
    RUN(test_duplicate_not_stored);
    RUN(test_restart_resets_lifecycle);
    RUN(test_exact_deadline);
    RUN(test_early_close);
    RUN(test_verdict_table);
#endif
    TEST_MAIN_END("test_lifecycle");
}
