/* Regression tests for the "Swiss clock" review (CHRONOGATE_MASTER_REWORK_SWISS_CLOCK_RU.md):
 *   P0-01 a late packet of an older generation must not look like a new restart;
 *   P0-03 BACKPRESSURE must not stall a stream forever;
 *   P0-04 every closed window has exactly one outcome and its close reason is counted.
 * Written against revision 8752375 first; there they build and fail (docs/baseline/). */
#include "cg_test.h"
#include "cg_test_util.h"

static cg_core_t g_core;
static collector_t g_col;

/* terminal window records (windows.csv) */
#define WMAX 4096u
static cg_window_record_t g_win[WMAX];
static uint32_t g_nwin;

static void window_sink(void *ctx, const cg_window_record_t *w)
{
    (void)ctx;
    if (g_nwin < WMAX) g_win[g_nwin++] = *w;
}

static const cg_window_record_t *window_by_id(uint64_t id)
{
    for (uint32_t i = 0; i < g_nwin; ++i) if (g_win[i].window_id == id) return &g_win[i];
    return NULL;
}

/* GPS reference, IMU and RADAR members, no silence monitoring (keeps the event stream small). */
static const char *const k_cfg_fmt =
    "[monitor]\n"
    "config_schema = 1\n"
    "tick = 50ms\n"
    "overflow_policy = %s\n"
    "[domain 1]\n"
    "kind = monotonic\n"
    "[source 1]\n"
    "name = IMU\n"
    "domain = 1\n"
    "reorder_window = 64\n"
    "max_lateness = 15ms\n"
    "rate_hz = 40\n"                  /* declared envelope (S32-01): 40 x 5 s fits 256 slots */
    "retention = %s\n"
    "silence_timeout = 0\n"
    "[source 2]\n"
    "name = RADAR\n"
    "domain = 1\n"
    "rate_hz = 50\n"
    "max_lateness = 20ms\n"
    "silence_timeout = 0\n"
    "[source 3]\n"
    "name = GPS\n"
    "domain = 1\n"
    "max_lateness = 0\n"
    "silence_timeout = 0\n"
    "[group 1]\n"
    "reference = 3\n"
    "members = 1@5ms, 2@30ms\n"
    "max_skew = 20ms\n"
    "timeout = 300ms\n";

#define TIMEOUT_NS (300 * MS)
#define TICK_NS (50 * MS)

static void init_core(const char *policy, const char *imu_retention)
{
    cg_config_t cfg;
    char text[2048];
    (void)snprintf(text, sizeof(text), k_cfg_fmt, policy, imu_retention);
    CHECK(load_config_or_die(text, &cfg) == 0);
    collector_reset(&g_col);
    CHECK(cg_core_init(&g_core, &cfg, collector_sink, &g_col) == 0);
    g_nwin = 0;
    cg_core_set_window_sink(&g_core, window_sink, NULL);
    cg_core_begin_session(&g_core, 1, T0);
}

/* The P0-04 ledger: one record and one outcome event per window, reason and status counters each
 * summing to the closed count, window ids unique and in creation order. */
static void check_window_ledger(void)
{
    uint64_t by_status = 0, by_reason = 0;
    const cg_align_group_t *g = &g_core.groups[0];
    for (uint32_t k = 0; k < (uint32_t)CG_WSTATUS_COUNT; ++k) by_status += g->by_status[k];
    for (uint32_t k = 0; k < (uint32_t)CG_CLOSE_COUNT; ++k) by_reason += g->by_reason[k];
    CHECK_EQ_U64(by_status, g->windows_closed);
    CHECK_EQ_U64(by_reason, g->windows_closed);
    CHECK_EQ_U64(g_nwin, g->windows_closed);
    CHECK_EQ_U64(g->windows_timed_out, g->by_reason[CG_CLOSE_TIMEOUT]);
    for (uint32_t i = 0; i < g_nwin; ++i) {
        uint32_t outcomes = 0;
        for (uint32_t j = 0; j < g_nwin; ++j) CHECK(j == i || g_win[j].window_id != g_win[i].window_id);
        CHECK(g_win[i].window_id >= 1u);
        CHECK_EQ_U64(g_win[i].matched + (g_win[i].members - g_win[i].matched), g_win[i].members);
        for (uint32_t e = 0; e < g_col.n; ++e) {
            const cg_event_t *ev = &g_col.ev[e];
            const int outcome = ev->type == CG_EV_ALIGN_OK || ev->type == CG_EV_SKEW_EXCEEDED ||
                                ev->type == CG_EV_SKEW_UNCERTAIN || ev->type == CG_EV_ALIGN_INCOMPLETE ||
                                ev->type == CG_EV_WINDOW_ABORTED;
            if (outcome && ev->window_id == g_win[i].window_id) {
                outcomes++;
                CHECK_EQ_U64(ev->close_reason, g_win[i].close_reason);
            }
        }
        CHECK_EQ_U64(outcomes, 1);
    }
}

static cg_ingest_result_t in1(cg_frame_wire_t f, uint64_t arrival)
{
    cg_ingest_result_t r;
    cg_core_ingest(&g_core, &f, 1, arrival, 1, &r);
    return r;
}

static uint32_t count_type(uint32_t type)
{
    return g_col.by_type[type];
}

/* window outcome events: exactly one per terminally closed window */
static uint32_t outcome_events(void)
{
    return count_type(CG_EV_ALIGN_OK) + count_type(CG_EV_SKEW_EXCEEDED) + count_type(CG_EV_SKEW_UNCERTAIN) +
           count_type(CG_EV_ALIGN_INCOMPLETE) + count_type(CG_EV_WINDOW_ABORTED);
}

/* ======================= P0-01: generations ======================= */

/* 1 -> 2 -> 3, then a late packet of generation 1: it is stale, not a fourth restart. */
static void test_tracker_old_generation_is_stale(void)
{
    cg_seq_tracker_t t;
    cg_seq_update_t u;
    CHECK(cg_seq_tracker_init(&t, 16, 32) == 0);
    CHECK(cg_seq_tracker_update(&t, 1, 10).outcome == CG_SEQT_FIRST);
    CHECK(cg_seq_tracker_update(&t, 2, 0).outcome == CG_SEQT_RESTART);
    CHECK(cg_seq_tracker_update(&t, 3, 0).outcome == CG_SEQT_RESTART);
    CHECK(cg_seq_tracker_update(&t, 3, 1).outcome == CG_SEQT_IN_ORDER);
    u = cg_seq_tracker_update(&t, 1, 11);
    CHECK(u.outcome == CG_SEQT_STALE_EPOCH);
    CHECK_EQ_U64(t.boot_id, 3);       /* generation 3 is still current */
    CHECK_EQ_U64(t.high_water, 1);    /* its sequence state is untouched */
    u = cg_seq_tracker_update(&t, 2, 5);
    CHECK(u.outcome == CG_SEQT_STALE_EPOCH);
    CHECK(cg_seq_tracker_update(&t, 3, 2).outcome == CG_SEQT_IN_ORDER);
}

/* The same generation repeated is not a restart; a wrap of the generation counter is refused. */
static void test_tracker_generation_repeat_and_exhaustion(void)
{
    cg_seq_tracker_t t;
    CHECK(cg_seq_tracker_init(&t, 8, 16) == 0);
    CHECK(cg_seq_tracker_update(&t, 7, 250).outcome == CG_SEQT_FIRST);
    for (uint64_t s = 251; s < 256 + 10; ++s) {   /* 8-bit sequence wraps inside one generation */
        CHECK(cg_seq_tracker_update(&t, 7, s & 0xFFu).outcome == CG_SEQT_IN_ORDER);
    }
    CHECK(cg_seq_tracker_update(&t, UINT64_MAX, 0).outcome == CG_SEQT_RESTART);
    /* generation counter would wrap to 0: never silently reused as a new epoch */
    CHECK(cg_seq_tracker_update(&t, 0, 0).outcome == CG_SEQT_STALE_EPOCH);
    CHECK(cg_seq_tracker_update(&t, 8, 0).outcome == CG_SEQT_STALE_EPOCH);
    CHECK_EQ_U64(t.boot_id, UINT64_MAX);
}

/* Core level: the stale packet must not abort windows, purge samples or count as a restart. */
static void test_core_old_generation_keeps_state(void)
{
    cg_ingest_result_t r;
    uint32_t aborted, depth, restarts;
    init_core("backpressure", "2s");
    r = in1(mkframe(2, 1, 1, 0, T0), T0 + MS);              /* RADAR generation 1 */
    r = in1(mkframe(2, 1, 2, 0, T0 + 50 * MS), T0 + 51 * MS); /* generation 2 */
    r = in1(mkframe(2, 1, 3, 0, T0 + 100 * MS), T0 + 101 * MS); /* generation 3 */
    CHECK_EQ_U64(count_type(CG_EV_SOURCE_RESTART), 2);
    /* an open window that needs the radar, and buffered IMU / radar samples */
    r = in1(mkframe(1, 1, 1, 0, T0 + 150 * MS), T0 + 151 * MS);
    r = in1(mkframe(2, 1, 3, 1, T0 + 150 * MS), T0 + 152 * MS);
    r = in1(mkframe(3, 1, 1, 0, T0 + 150 * MS), T0 + 190 * MS);
    CHECK_EQ_U64(g_core.groups[0].pending_count, 1);
    aborted = count_type(CG_EV_WINDOW_ABORTED);
    depth = cg_align_depth(&g_core.groups[0]);
    restarts = count_type(CG_EV_SOURCE_RESTART);

    r = in1(mkframe(2, 1, 1, 7, T0 + 20 * MS), T0 + 200 * MS); /* late packet of generation 1 */
    CHECK_EQ_U64(r.rejected, 1);
    CHECK_EQ_U64(count_type(CG_EV_STALE_EPOCH), 1);
    CHECK_EQ_U64(count_type(CG_EV_SOURCE_RESTART), restarts);
    CHECK_EQ_U64(count_type(CG_EV_WINDOW_ABORTED), aborted);
    CHECK_EQ_U64(g_core.groups[0].pending_count, 1);
    CHECK_EQ_U64(cg_align_depth(&g_core.groups[0]), depth);
    CHECK_EQ_U64(g_core.sources[1].seq.boot_id, 3);
    CHECK_EQ_U64(g_core.sources[1].seq.high_water, 1);
}

/* ======================= P0-03: progress under backpressure ======================= */

/* No reference at all, IMU at 100 Hz with a 5 s retention: 256 samples fill the buffer within
 * retention. On 8752375 every later batch is BUSY for ever (nothing ever frees a slot). */
static void test_member_without_reference_keeps_flowing(void)
{
    cg_ingest_result_t r;
    uint32_t busy = 0;
    uint64_t next_tick = T0;
    init_core("backpressure", "5s");
    for (uint64_t seq = 0; seq < 400; ++seq) {
        const uint64_t cap = T0 + seq * 10 * MS;
        while (next_tick <= cap + MS) {
            cg_core_tick(&g_core, next_tick);
            next_tick += TICK_NS;
        }
        r = in1(mkframe(1, 1, 1, seq, cap), cap + MS);
        busy += r.status == CG_STATUS_BUSY;
    }
    CHECK_EQ_U64(busy, 0);
    CHECK_EQ_U64(g_core.stats.frames_accepted, 400);
    CHECK(cg_align_depth(&g_core.groups[0]) <= CG_SOURCE_BUFFER_CAPACITY);
    /* every sample given up is reported: no silent loss */
    CHECK_EQ_U64(count_type(CG_EV_SAMPLE_EVICTED), 400u - CG_SOURCE_BUFFER_CAPACITY);
    CHECK_EQ_U64(g_core.groups[0].samples_evicted, 400u - CG_SOURCE_BUFFER_CAPACITY);
    CHECK_EQ_U64(count_type(CG_EV_QUEUE_OVERFLOW), 0);
    for (uint32_t i = 0; i < g_col.n; ++i) {
        if (g_col.ev[i].type == CG_EV_SAMPLE_EVICTED) CHECK(g_col.ev[i].value >= TIMEOUT_NS); /* waited */
    }
}

/* A burst fills the buffer at one instant: BUSY is correct then, but it must end once the
 * buffered samples have waited the group timeout (receive time) without any window needing them. */
static void test_burst_busy_is_bounded_by_timeout(void)
{
    cg_frame_wire_t batch[CG_MAX_BATCH];
    cg_ingest_result_t r;
    const uint64_t burst_at = T0 + 3000 * MS;
    uint64_t seq = 0;
    int ok_after = 0;
    init_core("backpressure", "5s");
    while (seq < CG_SOURCE_BUFFER_CAPACITY) {
        for (uint32_t i = 0; i < CG_MAX_BATCH; ++i, ++seq) batch[i] = mkframe(1, 1, 1, seq, T0 + seq * 10 * MS);
        cg_core_ingest(&g_core, batch, CG_MAX_BATCH, burst_at, 1, &r);
        CHECK(r.status == CG_STATUS_OK);
    }
    for (uint32_t i = 0; i < CG_MAX_BATCH; ++i) batch[i] = mkframe(1, 1, 1, seq + i, T0 + (seq + i) * 10 * MS);
    cg_core_ingest(&g_core, batch, CG_MAX_BATCH, burst_at, 2, &r);
    CHECK(r.status == CG_STATUS_BUSY);                 /* nothing has waited long enough yet */
    CHECK_EQ_U64(r.accepted, 0);
    for (uint64_t now = burst_at; now <= burst_at + TIMEOUT_NS + TICK_NS; now += TICK_NS) {
        cg_core_tick(&g_core, now);
        cg_core_ingest(&g_core, batch, CG_MAX_BATCH, now, 3, &r);  /* the client's bounded retry */
        if (r.status == CG_STATUS_OK) { ok_after = 1; break; }
        CHECK_EQ_U64(r.accepted, 0);                   /* BUSY is still all-or-nothing */
    }
    CHECK(ok_after);
    CHECK_EQ_U64(r.accepted, CG_MAX_BATCH);
    CHECK_EQ_U64(count_type(CG_EV_SAMPLE_EVICTED), CG_MAX_BATCH);
}

/* T22: while a window is open, the samples it needs are never given up, even under pressure;
 * samples outside its span are. The window ends with the IMU matched and no pressure flag. */
static void test_needed_samples_survive_pressure(void)
{
    const uint64_t R = T0 + 100 * MS;            /* GPS reference instant */
    cg_ingest_result_t r;
    uint64_t now = T0, next_tick = T0;
    uint64_t k = 0;
    int gps_sent = 0;
    init_core("backpressure", "5s");
    while (k < 600) {                             /* IMU at 1 kHz, radar silent */
        const uint64_t cap = T0 + k * MS;
        now = now > cap + MS ? now : cap + MS;
        while (next_tick <= now) { cg_core_tick(&g_core, next_tick); next_tick += TICK_NS; }
        if (!gps_sent && now >= R + 40 * MS) {
            r = in1(mkframe(3, 1, 1, 0, R), R + 40 * MS);
            CHECK(r.status == CG_STATUS_OK);
            gps_sent = 1;
        }
        r = in1(mkframe(1, 1, 1, k, cap), now);
        if (r.status == CG_STATUS_BUSY) { now += 10 * MS; continue; } /* bounded retry, same frame */
        ++k;
    }
    for (; next_tick <= now + TIMEOUT_NS + TICK_NS; next_tick += TICK_NS) cg_core_tick(&g_core, next_tick);
    {
        const cg_window_record_t *w = window_by_id(1);
        CHECK(w != NULL);
        if (w != NULL) {
            CHECK_EQ_U64(w->close_reason, CG_CLOSE_TIMEOUT);   /* radar never came */
            CHECK_EQ_U64(w->status, CG_WSTATUS_INCOMPLETE);
            CHECK_EQ_U64(w->matched, 1);                       /* the IMU sample was kept */
            CHECK_EQ_U64(w->pressure, 0);
        }
    }
    CHECK(count_type(CG_EV_SAMPLE_EVICTED) > 0u);
    for (uint32_t i = 0; i < g_col.n; ++i) {
        const cg_event_t *e = &g_col.ev[i];
        /* nothing inside [R - 5 ms, R + 5 ms] was evicted before the window closed */
        if (e->type == CG_EV_SAMPLE_EVICTED && e->arrival_ns < R + 40 * MS + TIMEOUT_NS) {
            CHECK(e->capture_ns < R - 5 * MS || e->capture_ns > R + 5 * MS);
        }
    }
    check_window_ledger();
}

/* A reference that arrives after the member samples of its span were evicted: the window says so
 * (pressure = 1) instead of looking like an ordinary missing sample. */
static void test_window_after_eviction_is_flagged(void)
{
    cg_frame_wire_t batch[CG_MAX_BATCH];
    cg_ingest_result_t r;
    const uint64_t burst_at = T0 + 3000 * MS;
    uint64_t seq = 0;
    cg_flush_result_t fr;
    init_core("backpressure", "5s");
    while (seq < CG_SOURCE_BUFFER_CAPACITY) {
        for (uint32_t i = 0; i < CG_MAX_BATCH; ++i, ++seq) batch[i] = mkframe(1, 1, 1, seq, T0 + seq * 10 * MS);
        cg_core_ingest(&g_core, batch, CG_MAX_BATCH, burst_at, 1, &r);
    }
    for (uint32_t i = 0; i < CG_MAX_BATCH; ++i) batch[i] = mkframe(1, 1, 1, seq + i, T0 + (seq + i) * 10 * MS);
    cg_core_ingest(&g_core, batch, CG_MAX_BATCH, burst_at + TIMEOUT_NS, 2, &r);  /* evicts t = 0..310 ms */
    CHECK(r.status == CG_STATUS_OK);
    r = in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), burst_at + TIMEOUT_NS + MS);    /* GPS for t = 100 ms */
    CHECK(r.status == CG_STATUS_OK);
    cg_core_flush(&g_core, burst_at + TIMEOUT_NS + 2 * MS, &fr);
    CHECK_EQ_U64(g_nwin, 1);
    if (g_nwin == 1) {
        CHECK_EQ_U64(g_win[0].pressure, 1);
        CHECK_EQ_U64(g_win[0].status, CG_WSTATUS_INCOMPLETE);
        CHECK_EQ_U64(g_win[0].close_reason, CG_CLOSE_FLUSH);
    }
    check_window_ledger();
}

/* T20: a mixed batch where one member does not fit is refused whole - the reference frame in it
 * opens no window and no sequence state moves. */
static void test_mixed_batch_is_all_or_nothing(void)
{
    cg_frame_wire_t batch[CG_MAX_BATCH];
    cg_ingest_result_t r;
    const uint64_t burst_at = T0 + 3000 * MS;
    uint64_t seq = 0;
    init_core("backpressure", "5s");
    while (seq < CG_SOURCE_BUFFER_CAPACITY) {
        for (uint32_t i = 0; i < CG_MAX_BATCH; ++i, ++seq) batch[i] = mkframe(1, 1, 1, seq, T0 + seq * 10 * MS);
        cg_core_ingest(&g_core, batch, CG_MAX_BATCH, burst_at, 1, &r);
    }
    batch[0] = mkframe(3, 1, 1, 0, T0 + 2900 * MS);             /* GPS: would open a window */
    batch[1] = mkframe(2, 1, 1, 0, T0 + 2900 * MS);             /* RADAR: has room */
    batch[2] = mkframe(1, 1, 1, seq, T0 + seq * 10 * MS);       /* IMU: full, nothing reclaimable */
    cg_core_ingest(&g_core, batch, 3, burst_at, 2, &r);
    CHECK(r.status == CG_STATUS_BUSY);
    CHECK_EQ_U64(r.accepted + r.rejected, 0);
    CHECK_EQ_U64(g_core.groups[0].pending_count, 0);             /* no window opened */
    CHECK_EQ_U64(g_core.sources[1].seq.has_first, 0);            /* radar sequence untouched */
    CHECK_EQ_U64(g_core.sources[2].seq.has_first, 0);            /* GPS sequence untouched */
    CHECK_EQ_U64(g_core.sources[0].seq.high_water, seq - 1u);
}

/* T15: ties pick the earlier sample (documented, deterministic); a second reference at the same
 * instant opens no second window; overlapping windows may use the same member sample, and the
 * retention after the first closes keeps what the second still needs. */
static void test_ties_and_overlapping_windows(void)
{
    const uint64_t R = T0 + 500 * MS;
    init_core("backpressure", "2s");
    (void)in1(mkframe(1, 1, 1, 0, R - 2 * MS), R);              /* IMU 2 ms before */
    (void)in1(mkframe(1, 1, 1, 1, R + 2 * MS), R + 3 * MS);     /* IMU 2 ms after: a tie */
    (void)in1(mkframe(2, 1, 1, 0, R + 1 * MS), R + 4 * MS);
    (void)in1(mkframe(3, 1, 1, 0, R), R + 40 * MS);             /* window A at R */
    (void)in1(mkframe(3, 1, 1, 1, R), R + 41 * MS);             /* same instant: no second window */
    CHECK_EQ_U64(g_core.groups[0].pending_count, 1);
    (void)in1(mkframe(3, 1, 1, 2, R + 4 * MS), R + 42 * MS);    /* window B overlaps A */
    CHECK_EQ_U64(g_core.groups[0].pending_count, 2);
    /* move the watermarks past both windows */
    (void)in1(mkframe(1, 1, 1, 2, R + 40 * MS), R + 45 * MS);
    (void)in1(mkframe(2, 1, 1, 1, R + 60 * MS), R + 61 * MS);
    CHECK_EQ_U64(g_nwin, 2);
    CHECK_EQ_U64(g_core.groups[0].by_status[CG_WSTATUS_OK], 2);
    for (uint32_t i = 0; i < g_nwin; ++i) {
        CHECK_EQ_U64(g_win[i].matched, 2);
        CHECK_EQ_U64(g_win[i].close_reason, CG_CLOSE_READY);
    }
    if (g_nwin == 2) {
        /* A: {ref R, IMU R-2 (tie -> the earlier sample), radar R+1} -> 3 ms; R+2 would give 2 ms */
        CHECK_EQ_U64(g_win[0].skew_ns, 3 * MS);
        /* B: {ref R+4, IMU R+2 (shared with no conflict), radar R+1} -> 3 ms */
        CHECK_EQ_U64(g_win[1].skew_ns, 3 * MS);
    }
    check_window_ledger();
}

/* ======================= P0-04: one outcome per window, counted reasons ======================= */

/* Every member matched, but the watermarks never passed: the window closes by TIMEOUT.
 * The result is OK and the TIMEOUT must still be counted (8752375 counts 0). */
static void test_ok_window_closed_by_timeout_is_counted(void)
{
    cg_ingest_result_t r;
    const uint64_t R = T0 + 100 * MS;
    init_core("backpressure", "2s");
    r = in1(mkframe(1, 1, 1, 0, R), R + MS);                 /* IMU at the reference instant */
    r = in1(mkframe(2, 1, 1, 0, R + 10 * MS), R + 11 * MS);  /* RADAR within 30 ms */
    r = in1(mkframe(3, 1, 1, 0, R), R + 40 * MS);            /* GPS opens the window */
    (void)r;
    for (uint64_t now = R + 50 * MS; now <= R + 40 * MS + TIMEOUT_NS + TICK_NS; now += TICK_NS) {
        cg_core_tick(&g_core, now);
    }
    CHECK_EQ_U64(g_core.groups[0].windows_closed, 1);
    CHECK_EQ_U64(count_type(CG_EV_ALIGN_OK), 1);
    CHECK_EQ_U64(g_core.groups[0].windows_timed_out, 1);
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_TIMEOUT], 1);
    CHECK_EQ_U64(g_core.groups[0].by_status[CG_WSTATUS_OK], 1);
    CHECK_EQ_U64(g_nwin, 1);
    if (g_nwin == 1) {
        CHECK_EQ_U64(g_win[0].status, CG_WSTATUS_OK);
        CHECK_EQ_U64(g_win[0].close_reason, CG_CLOSE_TIMEOUT);
        CHECK_EQ_U64(g_win[0].matched, 2);
        CHECK_EQ_U64(g_win[0].skew_valid, 1);
        CHECK_EQ_U64(g_win[0].skew_ns, 10 * MS);
    }
    CHECK_EQ_U64(count_type(CG_EV_WINDOW_TIMEOUT), 0); /* nobody was missing */
    check_window_ledger();
}

/* drop_oldest: the 33rd reference closes the oldest window for OVERFLOW. The members of that
 * window were not "flushed"; 8752375 reports WINDOW_FLUSHED and so mixes the two reasons. */
static void test_overflow_is_not_reported_as_flush(void)
{
    init_core("drop_oldest", "2s");
    for (uint64_t i = 0; i <= CG_MAX_PENDING_WINDOWS; ++i) {   /* all arrive before any timeout */
        (void)in1(mkframe(3, 1, 1, i, T0 + i * 10 * MS), T0 + 1000 * MS);
    }
    CHECK_EQ_U64(g_core.groups[0].windows_closed, 1);
    /* 8752375 reported WINDOW_FLUSHED here; the members are "not ready", the reason is OVERFLOW */
    CHECK_EQ_U64(count_type(CG_EV_MEMBER_NOT_READY), 2);
    for (uint32_t i = 0; i < g_col.n; ++i) {
        const cg_event_t *e = &g_col.ev[i];
        if (e->type == CG_EV_MEMBER_NOT_READY || e->type == CG_EV_ALIGN_INCOMPLETE) {
            CHECK_EQ_U64(e->close_reason, CG_CLOSE_OVERFLOW);
            CHECK_EQ_U64(e->window_id, 1);
        }
    }
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_OVERFLOW], 1);
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_FLUSH], 0);
    check_window_ledger();
}

/* Aborted windows are terminal too: closed == number of outcome events. */
static void test_closed_counts_every_terminal_window(void)
{
    cg_flush_result_t fr;
    init_core("backpressure", "2s");
    (void)in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), T0 + 140 * MS);
    (void)in1(mkframe(3, 1, 1, 1, T0 + 200 * MS), T0 + 240 * MS);
    (void)in1(mkframe(2, 1, 1, 0, T0 + 210 * MS), T0 + 241 * MS);
    (void)in1(mkframe(2, 1, 2, 0, T0 + 250 * MS), T0 + 251 * MS); /* radar restarts: 2 windows aborted */
    (void)in1(mkframe(3, 1, 1, 2, T0 + 300 * MS), T0 + 340 * MS);
    cg_core_flush(&g_core, T0 + 400 * MS, &fr);
    CHECK_EQ_U64(count_type(CG_EV_WINDOW_ABORTED), 2);
    CHECK_EQ_U64(outcome_events(), 3);
    CHECK_EQ_U64(g_core.groups[0].windows_closed, outcome_events());
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_RESTART], 2);
    CHECK_EQ_U64(g_core.groups[0].by_status[CG_WSTATUS_ABORTED], 2);
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_FLUSH], 1);
    CHECK_EQ_U64(fr.windows_closed, 3);       /* FLUSH_ACK: session totals */
    CHECK_EQ_U64(fr.windows_timed_out, 0);
    check_window_ledger();
}

/* A disconnect without FLUSH closes open windows with reason DISCONNECT, not FLUSH. */
static void test_disconnect_reason(void)
{
    init_core("backpressure", "2s");
    (void)in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), T0 + 140 * MS);
    cg_core_end_session(&g_core, T0 + 150 * MS, 1);
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_DISCONNECT], 1);
    CHECK_EQ_U64(g_core.groups[0].by_reason[CG_CLOSE_FLUSH], 0);
    CHECK_EQ_U64(count_type(CG_EV_MEMBER_NOT_READY), 2);
    CHECK_EQ_U64(count_type(CG_EV_CLIENT_DISCONNECTED), 1);
    check_window_ledger();
}

/* A busier run: restarts, timeouts, flush. The ledger invariants must hold throughout. */
static void test_ledger_invariants_under_mixed_traffic(void)
{
    cg_flush_result_t fr;
    uint64_t imu = 0, radar = 0, gps = 0, radar_gen = 1;
    init_core("backpressure", "2s");
    for (uint64_t t = 0; t < 3000; t += 10) {
        const uint64_t now = T0 + t * MS;
        (void)in1(mkframe(1, 1, 1, imu++, now - 2 * MS), now);
        if (t % 100 == 0) (void)in1(mkframe(3, 1, 1, gps++, now - 30 * MS), now);
        if (t % 50 == 0 && !(t >= 800 && t < 1400)) {                 /* radar, silent 0.8-1.4 s */
            if (t == 2000) { radar_gen = 2; radar = 0; }               /* restart: aborts the open window */
            (void)in1(mkframe(2, 1, radar_gen, radar++, now - 5 * MS), now);
        }
        if (t % 50 == 0) cg_core_tick(&g_core, now);
    }
    cg_core_flush(&g_core, T0 + 3100 * MS, &fr);
    CHECK(g_core.groups[0].by_reason[CG_CLOSE_READY] > 0u);
    CHECK(g_core.groups[0].by_reason[CG_CLOSE_TIMEOUT] > 0u);
    CHECK(g_core.groups[0].by_reason[CG_CLOSE_RESTART] > 0u);
    CHECK_EQ_U64(fr.windows_closed, g_core.groups[0].windows_closed);
    check_window_ledger();
}

/* A newer member sample must not age out a sample needed by an open window. */
static void test_retention_protects_pending(void)
{
    init_core("backpressure", "20ms");
    (void)in1(mkframe(1, 1, 1, 0, T0 + 100 * MS), T0 + 101 * MS);
    (void)in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), T0 + 102 * MS);
    (void)in1(mkframe(1, 1, 1, 1, T0 + 200 * MS), T0 + 201 * MS);
    (void)in1(mkframe(2, 1, 1, 0, T0 + 100 * MS), T0 + 202 * MS);
    cg_core_tick(&g_core, T0 + 402 * MS);
    CHECK_EQ_U64(g_nwin, 1);
    CHECK_EQ_U64(g_win[0].matched, 2);
    CHECK_EQ_U64(g_win[0].pressure, 0);
    check_window_ledger();
}

/* A delayed timer must not extend a window's receive-time deadline. */
static void test_deadline_boundary(void)
{
    for (int delta = -1; delta <= 1; ++delta) {
        const uint64_t deadline = T0 + 402 * MS;
        const uint64_t arrival = delta < 0 ? deadline - 1u : deadline + (uint64_t)delta;
        init_core("backpressure", "2s");
        (void)in1(mkframe(1, 1, 1, 0, T0 + 100 * MS), T0 + 101 * MS);
        (void)in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), T0 + 102 * MS);
        (void)in1(mkframe(2, 1, 1, 0, T0 + 100 * MS), arrival);
        cg_core_tick(&g_core, deadline + 2u);
        CHECK_EQ_U64(g_nwin, 1);
        CHECK_EQ_U64(g_win[0].matched, delta < 0 ? 2 : 1);
        CHECK_EQ_U64(g_win[0].close_reason, CG_CLOSE_TIMEOUT);
        check_window_ledger();
    }
}

/* Admission and commit must protect the same future references inside a batch. */
static void test_batch_reference_reservation(void)
{
    cg_frame_wire_t batch[2];
    cg_ingest_result_t r;
    cg_flush_result_t fr;
    const uint64_t now = T0 + 4000 * MS;
    init_core("backpressure", "5s");
    for (uint64_t i = 0; i < CG_SOURCE_BUFFER_CAPACITY; ++i)
        (void)in1(mkframe(1, 1, 1, i, T0 + i * 10 * MS), now);
    batch[0] = mkframe(1, 1, 1, CG_SOURCE_BUFFER_CAPACITY, T0 + 3000 * MS);
    batch[1] = mkframe(3, 1, 1, 0, T0);
    cg_core_ingest(&g_core, batch, 2, now + TIMEOUT_NS, 2, &r);
    CHECK_EQ_U64(r.status, CG_STATUS_OK);
    (void)in1(mkframe(2, 1, 1, 0, T0), now + TIMEOUT_NS + 1u);
    cg_core_flush(&g_core, now + TIMEOUT_NS + 2u, &fr);
    CHECK_EQ_U64(g_nwin, 1);
    CHECK_EQ_U64(g_win[0].matched, 2);
    CHECK_EQ_U64(g_win[0].pressure, 0);
    check_window_ledger();
}

static void test_late_reference_retention_is_flagged(void)
{
    cg_flush_result_t fr;
    init_core("backpressure", "20ms");
    (void)in1(mkframe(1, 1, 1, 0, T0 + 100 * MS), T0 + 101 * MS);
    (void)in1(mkframe(1, 1, 1, 1, T0 + 200 * MS), T0 + 201 * MS);
    (void)in1(mkframe(3, 1, 1, 0, T0 + 100 * MS), T0 + 202 * MS);
    (void)in1(mkframe(2, 1, 1, 0, T0 + 100 * MS), T0 + 203 * MS);
    cg_core_flush(&g_core, T0 + 204 * MS, &fr);
    CHECK_EQ_U64(g_nwin, 1);
    CHECK_EQ_U64(g_win[0].matched, 1);
    CHECK_EQ_U64(g_win[0].pressure, 1);
    check_window_ledger();
}

/* A late member can still serve a reference in the very same batch. */
static void test_late_member_reserved_reference(void)
{
    for (unsigned order = 0; order < 2u; ++order) {
        cg_frame_wire_t batch[2];
        cg_ingest_result_t r;
        cg_flush_result_t fr;
        init_core("backpressure", "20ms");
        (void)in1(mkframe(1, 1, 1, 0, T0 + 200 * MS), T0 + 201 * MS);
        batch[order] = mkframe(1, 1, 1, 1, T0 + 100 * MS);
        batch[1u-order] = mkframe(3, 1, 1, 0, T0 + 100 * MS);
        cg_core_ingest(&g_core, batch, 2, T0 + 202 * MS, 2, &r);
        CHECK_EQ_U64(r.status, CG_STATUS_OK);
        (void)in1(mkframe(2, 1, 1, 0, T0 + 100 * MS), T0 + 203 * MS);
        cg_core_flush(&g_core, T0 + 204 * MS, &fr);
        CHECK_EQ_U64(g_nwin, 1);
        CHECK_EQ_U64(g_win[0].matched, 2);
        check_window_ledger();
    }
}

/* Strict backpressure must never evict to admit a full batch. */
static void test_strict_backpressure(void)
{
    const uint64_t now = T0 + 4000 * MS;
    cg_ingest_result_t r;
    init_core("strict_backpressure", "5s");
    for (uint64_t i = 0; i < CG_SOURCE_BUFFER_CAPACITY; ++i) {
        r = in1(mkframe(1, 1, 1, i, T0 + i * 10 * MS), now);
        CHECK_EQ_U64(r.status, CG_STATUS_OK);
    }
    r = in1(mkframe(1, 1, 1, CG_SOURCE_BUFFER_CAPACITY, T0 + 3000 * MS), now + TIMEOUT_NS);
    CHECK_EQ_U64(r.status, CG_STATUS_BUSY);
    CHECK_EQ_U64(r.accepted, 0);
    CHECK_EQ_U64(r.rejected, 0);
    CHECK_EQ_U64(g_core.groups[0].members[0].count, CG_SOURCE_BUFFER_CAPACITY);
    CHECK_EQ_U64(g_core.groups[0].members[0].samples[0].t_ns, T0);
    CHECK_EQ_U64(g_core.groups[0].samples_evicted, 0);
    CHECK_EQ_U64(count_type(CG_EV_QUEUE_OVERFLOW), 0);
    CHECK_EQ_U64(count_type(CG_EV_SAMPLE_EVICTED), 0);
}

int main(void)
{
    RUN(test_tracker_old_generation_is_stale);
    RUN(test_tracker_generation_repeat_and_exhaustion);
    RUN(test_core_old_generation_keeps_state);
    RUN(test_member_without_reference_keeps_flowing);
    RUN(test_burst_busy_is_bounded_by_timeout);
    RUN(test_needed_samples_survive_pressure);
    RUN(test_window_after_eviction_is_flagged);
    RUN(test_mixed_batch_is_all_or_nothing);
    RUN(test_ties_and_overlapping_windows);
    RUN(test_ok_window_closed_by_timeout_is_counted);
    RUN(test_overflow_is_not_reported_as_flush);
    RUN(test_closed_counts_every_terminal_window);
    RUN(test_disconnect_reason);
    RUN(test_ledger_invariants_under_mixed_traffic);
    RUN(test_retention_protects_pending);
    RUN(test_deadline_boundary);
    RUN(test_batch_reference_reservation);
    RUN(test_late_reference_retention_is_flagged);
    RUN(test_late_member_reserved_reference);
    RUN(test_strict_backpressure);
    TEST_MAIN_END("test_swiss");
}
